// libwinplug.so: the native Linux VST2 plugin a DAW loads. One copy per bridged Windows plugin;
// `winplug sync` stamps each copy's winplug_cfg with what to launch. It starts the Wine host,
// then mostly just shuttles: audio/MIDI/parameters through shared memory, the rest over a socket.
#include "proto.h"
#include <csignal>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sched.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>

extern char** environ;

// key=value lines, written over the placeholder by the manager. Not const: it must stay a real
// 4 KiB blob in .data that the compiler can't fold away.
extern "C" {
__attribute__((visibility("default"), used)) char winplug_cfg[4096] = "WINPLUG_CFG_PLACEHOLDER";
}

static std::string cfg(const char* key) {
    std::string k = std::string(key) + "=";
    for (const char* p = winplug_cfg; *p;) {
        const char* e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (!strncmp(p, k.c_str(), k.size())) return std::string(p + k.size(), n - k.size());
        if (!e) break;
        p = e + 1;
    }
    return "";
}

// The `wine` of the build that is serving this prefix right now, or "". A prefix belongs to one
// wineserver for as long as anything runs in it (an invisible Windows service is enough), and a
// different Wine build cannot attach to it.
static std::string running_wine(const std::string& prefix) {
    struct stat st;
    if (stat(prefix.c_str(), &st)) return "";
    char tag[64];
    snprintf(tag, sizeof tag, "/server-%llx-%llx", (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
    std::string found;
    DIR* proc = opendir("/proc");
    for (dirent* e; proc && found.empty() && (e = readdir(proc));) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char exe[4096], cwd[4096];
        std::string base = std::string("/proc/") + e->d_name;
        ssize_t n = readlink((base + "/exe").c_str(), exe, sizeof exe - 1), m = readlink((base + "/cwd").c_str(), cwd, sizeof cwd - 1);
        if (n <= 0 || m <= 0) continue;
        std::string x(exe, n), c(cwd, m);
        const std::string name = "/wineserver";
        if (x.size() > name.size() && !x.compare(x.size() - name.size(), name.size(), name) && c.size() > strlen(tag)
            && !c.compare(c.size() - strlen(tag), strlen(tag), tag))
            found = x.substr(0, x.size() - name.size()) + "/wine";
    }
    if (proc) closedir(proc);
    return !found.empty() && !access(found.c_str(), X_OK) ? found : "";
}

struct Plugin {
    AEffect fx{};
    AudioMasterCb master = nullptr;
    Info info{};
    pid_t pid = -1;
    int ctl = -1, ntf = -1;
    Shm* shm = nullptr;
    std::atomic<float>* params = nullptr;
    std::atomic<uint8_t>* dirty = nullptr;
    std::vector<float*> in, out;
    std::mutex ctl_mtx, q_mtx;
    std::vector<Msg> queue; // notifications waiting for the DAW's UI thread
    std::thread ntf_thread;
    std::atomic<bool> dead{false}, editing{false};
    float sr = 44100;
    int block = 512, ed_w = 0, ed_h = 0, tick = 0;
    ERect rect{};
    std::vector<uint8_t> chunk;
    struct { int32_t numEvents; intptr_t reserved; VstEvent* events[MAX_EV]; } evs;
    VstMidiEvent mev[MAX_EV];

    intptr_t call(int32_t op, int32_t idx = 0, intptr_t val = 0, void* ptr = nullptr, float opt = 0) {
        return master ? master(&fx, op, idx, val, ptr, opt) : 0;
    }

    // Synchronous request to the host's main thread.
    bool rpc(uint32_t op, int a = 0, float f = 0, const void* payload = nullptr, size_t len = 0,
             Msg* reply = nullptr, std::vector<uint8_t>* out = nullptr) {
        std::lock_guard<std::mutex> l(ctl_mtx);
        Msg r;
        std::vector<uint8_t> tmp;
        if (dead || !send_msg(ctl, Msg{op, a, 0, f, 0}, payload, len) || !recv_msg(ctl, r, out ? *out : tmp)) {
            dead = true;
            return false;
        }
        if (reply) *reply = r;
        return true;
    }

    bool start(std::string& err) {
        std::string wine = cfg("wine"), host = cfg("host"), plugin = cfg("plugin"), format = cfg("format"), index = cfg("index");
        if (plugin.empty()) { err = "this copy was never configured, run `winplug sync`"; return false; }

        static std::atomic<int> counter{0};
        const char* rt = getenv("XDG_RUNTIME_DIR");
        std::string path = std::string(rt ? rt : "/tmp") + "/winplug-" + std::to_string(getpid()) + "-" + std::to_string(counter++) + ".sock";
        int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        strncpy(a.sun_path, path.c_str(), sizeof a.sun_path - 1);
        unlink(path.c_str());
        if (bind(ls, (sockaddr*)&a, sizeof a) || listen(ls, 2)) { err = "cannot create " + path; close(ls); return false; }

        // Environment: the DAW's, with the env.* config lines (WINEPREFIX) on top.
        std::vector<std::string> env;
        for (const char* p = winplug_cfg; *p;) {
            const char* e = strchr(p, '\n');
            std::string line(p, e ? (size_t)(e - p) : strlen(p));
            if (!line.compare(0, 4, "env.")) env.push_back(line.substr(4));
            // envdefault.* yields to the DAW's environment, so `WINEDEBUG=+x11drv reaper` works for debugging
            if (!line.compare(0, 11, "envdefault.") && !getenv(line.substr(11, line.find('=') - 11).c_str())) env.push_back(line.substr(11));
            if (!e) break;
            p = e + 1;
        }
        // If another Wine build already runs in this prefix, the configured one would just fail to
        // attach. A plugin that loads under the other build beats one that doesn't load.
        std::string prefix;
        for (auto& s : env) if (!s.compare(0, 11, "WINEPREFIX=")) prefix = s.substr(11);
        std::string other = prefix.empty() ? "" : running_wine(prefix);
        char* running = other.empty() ? nullptr : realpath(other.c_str(), nullptr);
        char* chosen = other.empty() ? nullptr : realpath(wine.c_str(), nullptr);
        if (running && (!chosen || strcmp(running, chosen))) {
            fprintf(stderr, "winplug: %s: %s is already running in %s, using it instead of %s\n", cfg("name").c_str(), other.c_str(), prefix.c_str(), wine.c_str());
            wine = other;
            for (auto& s : env) if (!s.compare(0, 9, "WINEPATH=")) s = "WINEPATH="; // that was for the configured build
            std::string vkd3d = other.substr(0, other.rfind("/bin/wine")) + "/lib/vkd3d/x86_64-windows";
            if (!access(vkd3d.c_str(), R_OK)) env.push_back("WINEPATH=" + vkd3d);
        }
        free(running);
        free(chosen);

        std::vector<char*> envp;
        for (char** e = environ; *e; e++) {
            bool overridden = false;
            for (auto& s : env) overridden |= !strncmp(*e, s.c_str(), s.find('=') + 1);
            if (!overridden) envp.push_back(*e);
        }
        for (auto& s : env) envp.push_back(s.data());
        envp.push_back(nullptr);

        const char* argv[] = {wine.c_str(), host.c_str(), path.c_str(), format.c_str(), plugin.c_str(), index.c_str(), nullptr};
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        std::string log = cfg("log");
        if (!log.empty()) { // host + Wine output; O_APPEND keeps concurrent instances from clobbering each other
            posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
            posix_spawn_file_actions_adddup2(&fa, 1, 2);
        }
        int rc = posix_spawnp(&pid, wine.c_str(), &fa, nullptr, (char* const*)argv, envp.data());
        posix_spawn_file_actions_destroy(&fa);
        if (rc) { err = "cannot run " + wine + ": " + strerror(rc); pid = -1; close(ls); unlink(path.c_str()); return false; }

        // The host connects twice. A cold prefix (first run after a Wine update) can take a while.
        int* fds[] = {&ctl, &ntf};
        for (int i = 0, waited = 0; i < 2;) {
            pollfd pf{ls, POLLIN, 0};
            if (poll(&pf, 1, 100) > 0) { *fds[i++] = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC); continue; }
            int st;
            if (waitpid(pid, &st, WNOHANG) == pid) { pid = -1; err = "the Wine host exited during startup, see " + log; break; }
            if ((waited += 100) > 180000) { err = "timed out waiting for the Wine host"; break; }
        }
        close(ls);
        unlink(path.c_str());
        if (ntf < 0) return false;

        char daw[256] = {};
        call(audioMasterGetProductString, 0, 0, daw);
        Msg r;
        std::vector<uint8_t> buf;
        if (!send_msg(ctl, Msg{OP_INFO, 0, 0, 0, 0}, daw, strlen(daw)) || !recv_msg(ctl, r, buf)) { err = "the Wine host died while loading the plugin, see " + log; return false; }
        if (r.a < 0 || buf.size() != sizeof(Info)) { err = std::string(buf.begin(), buf.end()); return false; }
        memcpy(&info, buf.data(), sizeof info);

        size_t size = shm_size(info);
        int fd = memfd_create("winplug", MFD_CLOEXEC);
        void* p = fd < 0 || ftruncate(fd, (off_t)size) ? MAP_FAILED : mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { err = "cannot create shared memory"; if (fd >= 0) close(fd); return false; }
        shm = (Shm*)p;
        params = shm->params();
        dirty = shm->dirty(info.num_params);
        for (int i = 0; i < info.num_in; i++) in.push_back(shm->audio(info.num_params, i));
        for (int i = 0; i < info.num_out; i++) out.push_back(shm->audio(info.num_params, info.num_in + i));
        bool ok = send_msg(ctl, Msg{OP_SHM, 0, 0, 0, 0}) && send_fd(ctl, fd) && recv_msg(ctl, r, buf);
        close(fd);
        if (!ok) { err = "the Wine host died during setup, see " + log; return false; }

        ntf_thread = std::thread([this] { notify_loop(); });
        return true;
    }

    ~Plugin() {
        if (ctl >= 0) { rpc(OP_QUIT); shutdown(ctl, SHUT_RDWR); }
        if (ntf >= 0) shutdown(ntf, SHUT_RDWR);
        if (ntf_thread.joinable()) ntf_thread.join();
        if (pid > 0) { // give the plugin 3 s to save its settings and leave, then insist
            int st, i = 0;
            while (waitpid(pid, &st, WNOHANG) == 0 && i++ < 60) usleep(50000);
            if (i > 60) { kill(pid, SIGKILL); waitpid(pid, &st, 0); }
        }
        if (ctl >= 0) close(ctl);
        if (ntf >= 0) close(ntf);
        if (shm) munmap(shm, shm_size(info));
    }

    void deliver(const Msg& m) {
        switch (m.op) {
        case N_AUTOMATE: call(audioMasterAutomate, m.a, 0, nullptr, m.f); break;
        case N_BEGIN_EDIT: call(audioMasterBeginEdit, m.a); break;
        case N_END_EDIT: call(audioMasterEndEdit, m.a); break;
        case N_RESIZE: ed_w = m.a; ed_h = m.b; call(audioMasterSizeWindow, m.a, m.b); break;
        case N_LATENCY: fx.initialDelay = m.a; call(audioMasterIOChanged); break;
        case N_UPDATE_DISPLAY: call(audioMasterUpdateDisplay); break;
        }
    }
    // With an editor open the DAW polls effEditIdle on its UI thread, so notifications wait for
    // that (resizing a window from a random thread crashes toolkits). Otherwise deliver directly.
    void notify_loop() {
        Msg m;
        while (read_all(ntf, &m, sizeof m)) {
            if (!editing) { deliver(m); continue; }
            std::lock_guard<std::mutex> l(q_mtx);
            queue.push_back(m);
        }
        dead = true; // host is gone; the DAW keeps running and gets silence
        if (shm) futex_wake(&shm->ack);
    }
    void drain() {
        std::vector<Msg> q;
        { std::lock_guard<std::mutex> l(q_mtx); q.swap(queue); }
        for (auto& m : q) deliver(m);
    }

    void str(uint32_t op, int idx, void* ptr) { // VST2 buffers are tiny and unsized, stay under 64
        std::vector<uint8_t> s;
        rpc(op, idx, 0, nullptr, 0, nullptr, &s);
        size_t n = s.size() < 63 ? s.size() : 63;
        memcpy(ptr, s.data(), n);
        ((char*)ptr)[n] = 0;
    }

    intptr_t dispatch(int32_t op, int32_t idx, intptr_t val, void* ptr, float opt) {
        switch (op) {
        case effGetParamName: str(OP_PARAM_NAME, idx, ptr); return 0;
        case effGetParamDisplay: str(OP_PARAM_TEXT, idx, ptr); return 0;
        case effGetParamLabel: str(OP_PARAM_LABEL, idx, ptr); return 0;
        case effGetProgramName: strcpy((char*)ptr, "Default"); return 0;
        case effGetProgramNameIndexed: strcpy((char*)ptr, "Default"); return 1;
        case effSetSampleRate: sr = opt; return 0;
        case effSetBlockSize: block = (int)val; return 0;
        case effMainsChanged: {
            Msg r{};
            if (val && rpc(OP_ACTIVATE, block, sr, nullptr, 0, &r)) fx.initialDelay = r.b;
            if (!val) rpc(OP_DEACTIVATE);
            return 0;
        }
        case effEditGetRect:
            if (!(info.flags & F_EDITOR)) return 0;
            rect = ERect{0, 0, (int16_t)(ed_h ? ed_h : 480), (int16_t)(ed_w ? ed_w : 640)}; // real size is known once open
            *(ERect**)ptr = &rect;
            return 1;
        case effEditOpen: {
            uint64_t xwin = (uint64_t)(uintptr_t)ptr;
            Msg r{};
            editing = true; // before the call: the plugin can ask for a resize while it is still opening
            if (!rpc(OP_EDIT_OPEN, 0, 0, &xwin, sizeof xwin, &r) || r.a <= 0) { editing = false; drain(); return 0; }
            // The DAW may have sized its window from the placeholder rect; correct it on the next idle.
            std::lock_guard<std::mutex> l(q_mtx);
            queue.push_back(Msg{N_RESIZE, r.a, r.b, 0, 0});
            return 1;
        }
        case effEditClose: editing = false; rpc(OP_EDIT_CLOSE); drain(); return 0;
        case effEditIdle: drain(); return 0;
        case effGetChunk:
            if (!rpc(OP_GET_STATE, 0, 0, nullptr, 0, nullptr, &chunk)) return 0;
            *(void**)ptr = chunk.data();
            return (intptr_t)chunk.size();
        case effSetChunk: rpc(OP_SET_STATE, 0, 0, ptr, (size_t)val); return 0;
        case effProcessEvents: { // audio thread, right before processReplacing
            VstEvents* e = (VstEvents*)ptr;
            for (int i = 0; shm && !dead && i < e->numEvents && shm->n_in < MAX_EV; i++) {
                VstMidiEvent* m = (VstMidiEvent*)e->events[i];
                if (m->type != kVstMidiType) continue;
                MidiEv& d = shm->ev_in[shm->n_in++];
                d.frame = m->deltaFrames;
                memcpy(d.data, m->midiData, 4);
            }
            return 1;
        }
        case effCanBeAutomated: return 1;
        case effGetPlugCategory: return info.flags & F_SYNTH ? 2 : 1;
        case effGetEffectName: case effGetProductString: strcpy((char*)ptr, info.name); return 1;
        case effGetVendorString: strcpy((char*)ptr, info.vendor); return 1;
        case effGetVendorVersion: return info.version;
        case effCanDo: {
            const char* s = (const char*)ptr;
            if (!strcmp(s, "receiveVstEvents") || !strcmp(s, "receiveVstMidiEvent")) return info.flags & F_MIDI_IN ? 1 : -1;
            if (!strcmp(s, "sendVstEvents") || !strcmp(s, "sendVstMidiEvent") || !strcmp(s, "receiveVstTimeInfo")) return 1;
            return 0;
        }
        case effGetVstVersion: return 2400;
        }
        return 0;
    }

    void process(float** hin, float** hout, int total) {
        // Never hand the plugin more frames than it was told to expect (effSetBlockSize), nor more
        // than the shared buffers hold; bigger host blocks are processed in several goes.
        const int chunk = block > 0 && block < MAX_BLOCK ? block : MAX_BLOCK;
        for (int off = 0; off < total; off += chunk) {
            int n = total - off < chunk ? total - off : chunk;
            bool ok = !dead;
            if (ok) {
                for (int c = 0; c < info.num_in; c++) memcpy(in[c], hin[c] + off, sizeof(float) * n);
                // Hand the host everything it can't ask for synchronously: transport and thread priority.
                VstTimeInfo* t = (VstTimeInfo*)call(audioMasterGetTime, 0, 0xffff);
                if (t) shm->time = *t;
                else { shm->time = VstTimeInfo{}; shm->time.sampleRate = sr; shm->time.tempo = 120; shm->time.flags = kVstTempoValid; }
                if (tick++ % 256 == 0) {
                    sched_param sp{};
                    sched_getparam(0, &sp);
                    shm->sched_policy = sched_getscheduler(0) & ~SCHED_RESET_ON_FORK;
                    shm->sched_prio = sp.sched_priority;
                }
                shm->nframes = n;
                uint32_t r = shm->req.load() + 1;
                shm->req.store(r);
                futex_wake(&shm->req);
                while (shm->ack.load() != r && !dead) {
                    timespec ts{0, 50'000'000};
                    futex_wait(&shm->ack, r - 1, &ts);
                }
                shm->n_in = 0; // ponytail: an oversized block gets all its MIDI in the first chunk
                ok = !dead;
            }
            for (int c = 0; c < info.num_out; c++) {
                if (ok) memcpy(hout[c] + off, out[c], sizeof(float) * n);
                else memset(hout[c] + off, 0, sizeof(float) * n);
            }
            if (ok && shm->n_out > 0) {
                evs.numEvents = shm->n_out < MAX_EV ? shm->n_out : MAX_EV;
                evs.reserved = 0;
                for (int i = 0; i < evs.numEvents; i++) {
                    mev[i] = VstMidiEvent{kVstMidiType, sizeof(VstMidiEvent), shm->ev_out[i].frame, 0, 0, 0, {}, 0, 0, 0, 0};
                    memcpy(mev[i].midiData, shm->ev_out[i].data, 3);
                    evs.events[i] = (VstEvent*)&mev[i];
                }
                call(audioMasterProcessEvents, 0, 0, &evs);
            }
        }
    }
};

static Plugin* self(AEffect* fx) { return (Plugin*)fx->object; }

static intptr_t dispatcher(AEffect* fx, int32_t op, int32_t idx, intptr_t val, void* ptr, float opt) {
    Plugin* p = self(fx);
    if (op == effClose) { delete p; return 0; }
    return p->dispatch(op, idx, val, ptr, opt);
}
static void set_parameter(AEffect* fx, int32_t i, float v) {
    Plugin* p = self(fx);
    if (i < 0 || i >= p->info.num_params) return;
    p->params[i].store(v, std::memory_order_relaxed);
    p->dirty[i].fetch_or(DIRTY_RT | DIRTY_UI);
    p->shm->dirty_rt.store(1);
    p->shm->dirty_ui.store(1);
}
static float get_parameter(AEffect* fx, int32_t i) {
    Plugin* p = self(fx);
    return i >= 0 && i < p->info.num_params ? p->params[i].load(std::memory_order_relaxed) : 0;
}
static void process_replacing(AEffect* fx, float** in, float** out, int32_t n) { self(fx)->process(in, out, n); }
static void process_accumulating(AEffect*, float**, float**, int32_t) {} // pre-2.4 API, no host uses it

extern "C" __attribute__((visibility("default"))) AEffect* VSTPluginMain(AudioMasterCb master) {
    Plugin* p = new Plugin;
    p->master = master;
    std::string err;
    if (!p->start(err)) {
        fprintf(stderr, "winplug: %s: %s\n", cfg("name").c_str(), err.c_str());
        delete p;
        return nullptr;
    }
    AEffect& fx = p->fx;
    fx.magic = kVstMagic;
    fx.dispatcher = dispatcher;
    fx.process = process_accumulating;
    fx.setParameter = set_parameter;
    fx.getParameter = get_parameter;
    fx.processReplacing = process_replacing;
    fx.numPrograms = 1;
    fx.numParams = p->info.num_params;
    fx.numInputs = p->info.num_in;
    fx.numOutputs = p->info.num_out;
    fx.flags = effFlagsCanReplacing | effFlagsProgramChunks | (p->info.flags & F_EDITOR ? effFlagsHasEditor : 0)
             | (p->info.flags & F_SYNTH ? effFlagsIsSynth : 0);
    fx.initialDelay = p->info.latency;
    fx.uniqueID = p->info.uid;
    fx.version = p->info.version;
    fx.object = p;
    return &fx;
}
