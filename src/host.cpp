// winplug-host.exe.so <socket> <vst2|vst3|clap> <plugin path> <index>
// winplug-host.exe.so --probe <vst2|vst3|clap> <plugin path>
//
// Threads: main = Win32 message loop, runs every control request and all plugin UI code.
//          reader = blocks on the control socket, SendMessage()s each request to main.
//          audio = waits on the shm futex, runs Backend::process().
#include "host.h"
#include <cstdio>
#include <mutex>
#include <dxgi.h>
#include <ole2.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/un.h>
#include <xmmintrin.h>

const char* g_daw = "winplug";
double g_sr = 44100;
int g_block = 512;

static Backend* g_be;
static Shm* g_shm;
static std::atomic<float>* g_params;
static std::atomic<uint8_t>* g_dirty;
static int g_np;
static std::vector<float*> g_in, g_out;
static int g_ctl = -1, g_ntf = -1;
static HWND g_wnd, g_editor;
static DWORD g_main_tid;
static std::mutex g_audio_mtx, g_ntf_mtx;
static bool g_active;  // guarded by g_audio_mtx
static int g_rpc_depth;
static unsigned g_xwin;

bool x_embed(unsigned child, unsigned parent); // xembed.cpp
void x_focus(unsigned win);
void x_sync_pos(unsigned win, bool force);
static void fix_dxgi();

enum { WM_RPC = WM_APP + 1, WM_WAKE, WM_BYE, WM_RESIZE };
struct Rpc { Msg m; std::vector<uint8_t> in, out; Msg r; };

std::string utf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, 0);
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

void json_line(int index, const std::string& name, const std::string& vendor) {
    auto esc = [](const std::string& s) {
        std::string o;
        for (unsigned char c : s) {
            if (c == '"' || c == '\\') { o += '\\'; o += c; }
            else if (c >= 0x20) o += c;
        }
        return o;
    };
    printf("WINPLUG {\"index\":%d,\"name\":\"%s\",\"vendor\":\"%s\"}\n", index, esc(name).c_str(), esc(vendor).c_str());
    fflush(stdout);
}

bool host_on_main() { return GetCurrentThreadId() == g_main_tid; }
void host_wake() { PostMessageW(g_wnd, WM_WAKE, 0, 0); }

void host_notify(uint32_t op, int a, int b, float f) {
    Msg m{op, a, b, f, 0};
    std::lock_guard<std::mutex> l(g_ntf_mtx);
    // ponytail: DONTWAIT so the audio thread never blocks here; a full socket buffer drops the notification.
    // (Whole or nothing: Linux queues a unix-socket message this small as one piece, so framing survives.)
    send(g_ntf, &m, sizeof m, MSG_NOSIGNAL | MSG_DONTWAIT);
}

void host_automate(int idx, float v, bool to_processor) {
    if (!g_shm || idx < 0 || idx >= g_np) return;
    g_params[idx].store(v, std::memory_order_relaxed);
    if (to_processor) {
        g_dirty[idx].fetch_or(DIRTY_RT);
        g_shm->dirty_rt.store(1);
    }
    host_notify(N_AUTOMATE, idx, 0, v);
}

void host_param_out(int idx, float v) {
    if (!g_shm || idx < 0 || idx >= g_np) return;
    g_params[idx].store(v, std::memory_order_relaxed);
    g_dirty[idx].fetch_or(DIRTY_UI);
    g_shm->dirty_ui.store(1);
}

void host_latency(int samples) {
    if (!g_be) return; // plugins announce latency from inside their constructor; Info is read after that anyway
    g_be->info.latency = samples;
    host_notify(N_LATENCY, samples);
}

// Bring one cached value up to date with the plugin. A value still on its way to the plugin (dirty)
// is newer than anything the plugin can report, and stays: overwriting it would send the stale
// reading to the plugin in its place. Compare-exchange, so a DAW write in between wins too.
static void refresh_param(int i) {
    float seen = g_params[i].load(std::memory_order_relaxed);
    if (!g_dirty[i].load(std::memory_order_relaxed)) g_params[i].compare_exchange_strong(seen, g_be->get_param(i), std::memory_order_relaxed);
}

void host_params_changed() {
    if (!g_shm) return;
    for (int i = 0; i < g_np; i++) refresh_param(i);
    host_notify(N_UPDATE_DISPLAY);
}

void host_resize(int w, int h) {
    if (!g_editor || w <= 0 || h <= 0) return;
    if (!host_on_main()) { PostMessageW(g_wnd, WM_RESIZE, w, h); return; } // SetWindowPos from another thread can deadlock
    SetWindowPos(g_editor, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    host_notify(N_RESIZE, w, h);
}

void host_midi_out(Shm& shm, int frame, uint8_t a, uint8_t b, uint8_t c) {
    if (shm.n_out >= MAX_EV) return;
    shm.ev_out[shm.n_out++] = MidiEv{frame, {a, b, c, 0}};
}

// ---- editor -------------------------------------------------------------------------------
// The plugin draws into a plain Wine top-level window, whose X11 window gets embedded in the DAW's.

static void pump() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static LRESULT CALLBACK editor_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_CLOSE) return 0; // the DAW closes editors, not the window manager
    if (msg == WM_MOUSEACTIVATE && g_xwin) x_focus(g_xwin); // clicking the plugin gives it the keyboard
    return DefWindowProcW(h, msg, w, l);
}

static void editor_close() {
    if (!g_editor) return;
    g_be->editor_close();
    DestroyWindow(g_editor);
    g_editor = nullptr;
    g_xwin = 0;
}

static bool editor_open(unsigned parent, int& w, int& h) {
    editor_close();
    g_editor = CreateWindowExW(0, L"winplug-editor", L"winplug", WS_POPUP | WS_CLIPCHILDREN, 0, 0, 640, 480,
                               nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    w = h = 0;
    fix_dxgi(); // before the plugin's first paint
    if (!g_be->editor_open(g_editor, w, h)) {
        DestroyWindow(g_editor);
        g_editor = nullptr;
        return false;
    }
    if (w <= 0 || h <= 0) { w = 640; h = 480; }
    SetWindowPos(g_editor, nullptr, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    g_xwin = (unsigned)(uintptr_t)GetPropA(g_editor, "__wine_x11_whole_window");
    if (!g_xwin || !x_embed(g_xwin, parent)) {
        fprintf(stderr, "winplug: could not embed the editor (not running on X11?), it will float\n");
        g_xwin = 0;
    }
    pump(); // let Wine handle the reparent + embed events before the window is mapped
    ShowWindow(g_editor, SW_SHOWNA);
    if (g_xwin) x_sync_pos(g_xwin, true);
    return true;
}

// Two things Wine's DXGI lacks and JUCE editors depend on, patched in once a plugin has loaded it.
//
// Stock Wine and Proton leave IDXGIOutput::WaitForVBlank unimplemented (E_NOTIMPL). JUCE plugins
// drive all repainting from it, so their editors freeze after the first frame. Every output object
// shares one vtable, so give it a working implementation: wait one refresh interval.
// The other is composition swap chains, see d2d.cpp.
DWORD g_frame_ms = 16;
static HRESULT WINAPI wait_for_vblank(IDXGIOutput*) { Sleep(g_frame_ms); return S_OK; }
void fix_composition(HMODULE dxgi); // d2d.cpp

static void fix_dxgi() {
    static bool done;
    HMODULE dxgi = done ? nullptr : GetModuleHandleA("dxgi.dll");
    if (!dxgi) return; // only plugins that use DXGI need it
    done = true;
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 250)
        g_frame_ms = 1000 / dm.dmDisplayFrequency;
    fix_composition(dxgi);

    IDXGIFactory* f = nullptr;
    IDXGIAdapter* a = nullptr;
    IDXGIOutput* o = nullptr;
    // Looked up at runtime on purpose: importing dxgi.dll would stop the host from starting at all
    // wherever Wine's Direct3D stack can't load, even for plugins that never touch it.
    auto create = (HRESULT (WINAPI*)(REFIID, void**))GetProcAddress(dxgi, "CreateDXGIFactory");
    if (!create || FAILED(create(__uuidof(IDXGIFactory), (void**)&f))) return;
    if (SUCCEEDED(f->EnumAdapters(0, &a)) && SUCCEEDED(a->EnumOutputs(0, &o)) && o->WaitForVBlank() == E_NOTIMPL) {
        void** slot = *(void***)o + 10; // IUnknown 3 + IDXGIObject 4 + GetDesc, GetDisplayModeList, FindClosestMatchingMode
        DWORD prot;
        if (VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &prot)) {
            *slot = (void*)wait_for_vblank;
            VirtualProtect(slot, sizeof *slot, prot, &prot);
        }
    }
    if (o) o->Release();
    if (a) a->Release();
    f->Release();
}

// ---- control requests (main thread) --------------------------------------------------------

static void set_active(bool on, double sr = 0, int block = 0) {
    std::lock_guard<std::mutex> l(g_audio_mtx);
    if (g_active) g_be->deactivate();
    g_active = false;
    if (on) {
        g_sr = sr;
        g_block = block;
        g_active = g_be->activate(sr, block);
    }
}

void host_reactivate() { // main thread: the plugin asked to be restarted (latency or port change)
    if (!g_active) return;
    set_active(true, g_sr, g_block);
    host_notify(N_LATENCY, g_be->info.latency);
}

static void handle(Rpc& q) {
    q.r = Msg{q.m.op, 0, 0, 0, 0};
    switch (q.m.op) {
    case OP_ACTIVATE:
        set_active(true, q.m.f, q.m.a);
        q.r.a = g_active;
        q.r.b = g_be->info.latency;
        break;
    case OP_DEACTIVATE: set_active(false); break;
    case OP_PARAM_NAME: case OP_PARAM_TEXT: case OP_PARAM_LABEL: {
        std::string s = q.m.a >= 0 && q.m.a < g_np ? g_be->param_str(q.m.op - OP_PARAM_NAME, q.m.a) : "";
        q.out.assign(s.begin(), s.end());
        break;
    }
    case OP_GET_STATE: q.out = g_be->save(); break;
    case OP_SET_STATE:
        // Loaded state supersedes parameter changes still in flight; applying them afterwards
        // would overwrite what was just restored.
        for (int i = 0; i < g_np; i++) g_dirty[i].store(0);
        q.r.a = g_be->load(q.in.data(), q.in.size());
        host_params_changed();
        break;
    case OP_EDIT_OPEN: {
        uint64_t xparent = 0;
        if (q.in.size() == sizeof xparent) memcpy(&xparent, q.in.data(), sizeof xparent);
        int w = 0, h = 0;
        if (editor_open((unsigned)xparent, w, h)) { q.r.a = w; q.r.b = h; }
        break;
    }
    case OP_EDIT_CLOSE: editor_close(); break;
    case OP_QUIT: PostMessageW(g_wnd, WM_BYE, 0, 0); break;
    }
}

static void on_timer() {
    if (g_editor) fix_dxgi(); // for plugins that only load DXGI once their editor is up
    static unsigned tick;
    if (g_xwin && ++tick % 8 == 0) x_sync_pos(g_xwin, false); // ~4x a second
    if (g_rpc_depth) return; // a plugin pumping messages inside a request must not get idle() re-entered
    Shm* s = g_shm;
    bool active;
    { std::lock_guard<std::mutex> l(g_audio_mtx); active = g_active; }
    if (!active && s->dirty_rt.exchange(0))
        for (int i = 0; i < g_np; i++)
            if (g_dirty[i].load(std::memory_order_relaxed) & DIRTY_RT) {
                g_dirty[i].fetch_and((uint8_t)~DIRTY_RT);
                g_be->set_param(i, g_params[i].load(std::memory_order_relaxed), CTX_IDLE);
            }
    if (s->dirty_ui.exchange(0))
        for (int i = 0; i < g_np; i++)
            if (g_dirty[i].load(std::memory_order_relaxed) & DIRTY_UI) {
                g_dirty[i].fetch_and((uint8_t)~DIRTY_UI);
                g_be->set_param(i, g_params[i].load(std::memory_order_relaxed), CTX_UI);
            }
    // Plugins change parameters without telling the host (state loads that finish later, program
    // changes), and the shim answers getParameter from the shared cache. Keep the cache honest by
    // re-reading a slice every tick.
    static int cursor;
    for (int k = 0; k < 512 && k < g_np; k++, cursor = (cursor + 1) % g_np) refresh_param(cursor);
    g_be->idle();
}

static LRESULT CALLBACK msg_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
    case WM_RPC:
        g_rpc_depth++;
        handle(*(Rpc*)l);
        g_rpc_depth--;
        return 0;
    case WM_TIMER: on_timer(); return 0;
    case WM_WAKE: if (!g_rpc_depth) g_be->idle(); return 0;
    case WM_BYE: PostQuitMessage(0); return 0;
    case WM_RESIZE: host_resize((int)w, (int)l); return 0;
    }
    return DefWindowProcW(h, msg, w, l);
}

static DWORD WINAPI reader_thread(void*) {
    Rpc q;
    while (recv_msg(g_ctl, q.m, q.in)) {
        q.out.clear();
        SendMessageW(g_wnd, WM_RPC, 0, (LPARAM)&q);
        if (!send_msg(g_ctl, q.r, q.out.data(), q.out.size())) break;
    }
    PostMessageW(g_wnd, WM_BYE, 0, 0); // DAW closed the plugin, or died
    return 0;
}

static DWORD WINAPI audio_thread(void*) {
    Shm* s = g_shm;
    _mm_setcsr(_mm_getcsr() | 0x8040); // flush denormals, like DAW audio threads do
    int pol = -1, prio = -1;
    uint32_t seen = 0;
    for (;;) {
        uint32_t r;
        while ((r = s->req.load()) == seen) futex_wait(&s->req, seen);
        seen = r;
        if (s->sched_policy != pol || s->sched_prio != prio) {
            pol = s->sched_policy;
            prio = s->sched_prio;
            sched_param sp{};
            sp.sched_priority = prio;
            sched_setscheduler(0, pol, &sp); // 0 = this thread; fails harmlessly without rtprio rights
        }
        {
            std::lock_guard<std::mutex> l(g_audio_mtx);
            int n = s->nframes;
            s->n_out = 0;
            if (g_active && n > 0 && n <= MAX_BLOCK) {
                if (s->dirty_rt.exchange(0))
                    for (int i = 0; i < g_np; i++)
                        if (g_dirty[i].load(std::memory_order_relaxed) & DIRTY_RT) {
                            g_dirty[i].fetch_and((uint8_t)~DIRTY_RT);
                            g_be->set_param(i, g_params[i].load(std::memory_order_relaxed), CTX_RT);
                        }
                g_be->process(*s, g_in.data(), g_out.data(), n);
            } else
                for (float* o : g_out) memset(o, 0, sizeof(float) * (n > 0 && n <= MAX_BLOCK ? n : MAX_BLOCK));
        }
        s->ack.store(seen);
        futex_wake(&s->ack);
    }
}

// ---- startup -------------------------------------------------------------------------------

// No std::wstring anywhere in the host: winelib's wchar_t is 16-bit, libstdc++'s is not.
static const WCHAR* dos_path(const char* unix_path) {
    typedef WCHAR* (CDECL *Fn)(const char*);
    Fn fn = (Fn)GetProcAddress(GetModuleHandleA("kernel32"), "wine_get_dos_file_name");
    return fn ? fn(unix_path) : nullptr; // leaked on purpose, one per process
}

static int connect_to(const char* path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, path, sizeof a.sun_path - 1);
    return connect(fd, (sockaddr*)&a, sizeof a) == 0 ? fd : -1;
}

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: winplug-host <socket|--probe> <vst2|vst3|clap> <plugin> [index]\n"); return 2; }
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX); // no crash dialogs
    // Must come before any window exists. Modern plugins are per-monitor DPI aware; hosting them
    // inside an unaware window makes Wine scale one and not the other (offset clicks, no repaints).
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    OleInitialize(nullptr);
    g_main_tid = GetCurrentThreadId();
    std::string fmt = argv[2];
    const WCHAR* path = dos_path(argv[3]);

    if (!strcmp(argv[1], "--probe")) {
        if (!path && fmt != "ping") return 1;
        if (fmt == "ping") json_line(0, "ok", ""); // "can this Wine run the host in this prefix at all"
        else if (fmt == "vst2") probe_vst2(path);
        else if (fmt == "vst3") probe_vst3(path);
        else if (fmt == "clap") probe_clap(path);
        TerminateProcess(GetCurrentProcess(), 0); // skip DLL teardown, some plugins hang in it
    }

    if ((g_ctl = connect_to(argv[1])) < 0 || (g_ntf = connect_to(argv[1])) < 0) { perror("winplug: connect"); return 1; }

    // Handshake: DAW name in, Info out, then the shim sizes and sends the shared memory.
    Msg m;
    std::vector<uint8_t> buf;
    if (!recv_msg(g_ctl, m, buf)) return 1;
    static std::string daw(buf.begin(), buf.end());
    if (!daw.empty()) g_daw = daw.c_str();

    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = msg_proc;
    wc.lpszClassName = L"winplug-msg";
    RegisterClassW(&wc);
    wc.lpfnWndProc = editor_proc;
    wc.lpszClassName = L"winplug-editor";
    wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);
    g_wnd = CreateWindowExW(0, L"winplug-msg", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);

    std::string err = "unknown format " + fmt;
    int index = argc > 4 ? atoi(argv[4]) : 0;
    if (!path) err = std::string("cannot map path into the prefix: ") + argv[3];
    else if (fmt == "vst2") g_be = make_vst2(path, index, err);
    else if (fmt == "vst3") g_be = make_vst3(path, index, err);
    else if (fmt == "clap") g_be = make_clap(path, index, err);
    if (!g_be) {
        fprintf(stderr, "winplug: %s: %s\n", argv[3], err.c_str());
        send_msg(g_ctl, Msg{OP_INFO, -1, 0, 0, 0}, err.data(), err.size());
        return 1;
    }
    send_msg(g_ctl, Msg{OP_INFO, 0, 0, 0, 0}, &g_be->info, sizeof(Info));

    if (!recv_msg(g_ctl, m, buf) || m.op != OP_SHM) return 1;
    int fd = recv_fd(g_ctl);
    size_t size = shm_size(g_be->info);
    void* p = fd < 0 ? MAP_FAILED : mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { perror("winplug: shm"); return 1; }
    close(fd);
    mlock(p, size);
    g_np = g_be->info.num_params;
    g_params = ((Shm*)p)->params();
    g_dirty = ((Shm*)p)->dirty(g_np);
    for (int i = 0; i < g_be->info.num_in; i++) g_in.push_back(((Shm*)p)->audio(g_np, i));
    for (int i = 0; i < g_be->info.num_out; i++) g_out.push_back(((Shm*)p)->audio(g_np, g_be->info.num_in + i));
    for (int i = 0; i < g_np; i++) g_params[i].store(g_be->get_param(i), std::memory_order_relaxed);
    g_shm = (Shm*)p;
    send_msg(g_ctl, Msg{OP_SHM, 0, 0, 0, 0});

    CreateThread(nullptr, 0, audio_thread, nullptr, 0, nullptr);
    CreateThread(nullptr, 0, reader_thread, nullptr, 0, nullptr);
    SetTimer(g_wnd, 1, 30, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    KillTimer(g_wnd, 1);
    editor_close();
    g_audio_mtx.lock(); // parks the audio thread for good
    if (g_active) g_be->deactivate();
    delete g_be;
    TerminateProcess(GetCurrentProcess(), 0); // skip DLL teardown, some plugins hang in it
    return 0;
}
