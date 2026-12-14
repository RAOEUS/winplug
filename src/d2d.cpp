// Direct2D editors on Wine: the two things JUCE 8 needs and Wine and DXVK don't have.
//
// 1. Composition swap chains. Such an editor renders into a swap chain from
//    IDXGIFactory2::CreateSwapChainForComposition and puts it on screen with DirectComposition.
//    Neither exists, the plugin retries forever and the editor stays blank. Here the plugin draws
//    into an ordinary texture instead, DirectComposition shrinks to "which window is this for",
//    and Present copies the texture into a normal swap chain on that window.
// 2. Direct2D layers. PushLayer/PopLayer are stubs. JUCE clips every repaint of more than one
//    rectangle with a layer and then clears "inside" it, so with the stubs each repaint wipes the
//    whole editor and only what is animating gets drawn back. Here drawing between Push and Pop
//    goes to a spare bitmap, which Pop paints onto the real target through the layer's mask,
//    opacity and opacity brush.
//
// Plain C COM here (CINTERFACE): the stand-in objects are hand-filled vtables, where every method
// a plugin isn't known to need answers E_NOTIMPL.
// ponytail: one visual showing one of our swap chains, made by DCompositionCreateDevice. Visual
// trees, composition surfaces and DCompositionCreateDevice2/3 are not emulated; add when a plugin
// needs them. Layers are only fixed once a composition swap chain is asked for, which is when a
// plugin that needs them shows up; call fix_layers() from elsewhere if another kind does.
#ifndef __x86_64__
#error "patch_entry() below writes x86-64 machine code"
#endif
#define CINTERFACE
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <initguid.h>
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <vector>

extern DWORD g_frame_ms; // host.cpp

static IDXGISwapChain2Vtbl chain_vtbl;
static IDCompositionDeviceVtbl device_vtbl;
static IDCompositionTargetVtbl target_vtbl;
static IDCompositionVisualVtbl visual_vtbl;

static HRESULT WINAPI not_impl() { return E_NOTIMPL; } // fits any slot: the caller owns the stack

static void poke(void* at, const void* bytes, size_t n) {
    DWORD prot;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &prot)) return;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, prot, &prot);
    FlushInstructionCache(GetCurrentProcess(), at, n);
}

static void patch_entry(void* fn, void* to) { // make fn jump straight to `to`
    BYTE jmp[12] = {0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0}; // mov rax, to; jmp rax
    memcpy(jmp + 2, &to, sizeof to);
    poke(fn, jmp, sizeof jmp);
}

// ---- layers -------------------------------------------------------------------------------

struct Layer {
    ID2D1DeviceContext* ctx;
    ID2D1Image* target;       // what the context drew to before the layer
    ID2D1Bitmap1* content;    // what it draws to until PopLayer; null if that couldn't be set up
    D2D1_LAYER_PARAMETERS1 p; // its mask and opacity brush are held
    D2D1_MATRIX_3X2_F world;  // the transform at PushLayer, which the mask and bounds are in
};
static std::vector<Layer> g_layers; // every context's, innermost last
static std::mutex g_layers_mtx;     // plugins may draw images off the main thread

// Row-vector 3x2 matrices as six floats: 11 12 21 22 31 32.
static D2D1_MATRIX_3X2_F mul(const D2D1_MATRIX_3X2_F& ma, const D2D1_MATRIX_3X2_F& mb) {
    const float *a = (const float*)&ma, *b = (const float*)&mb;
    D2D1_MATRIX_3X2_F mr;
    float* r = (float*)&mr;
    r[0] = a[0] * b[0] + a[1] * b[2];
    r[1] = a[0] * b[1] + a[1] * b[3];
    r[2] = a[2] * b[0] + a[3] * b[2];
    r[3] = a[2] * b[1] + a[3] * b[3];
    r[4] = a[4] * b[0] + a[5] * b[2] + b[4];
    r[5] = a[4] * b[1] + a[5] * b[3] + b[5];
    return mr;
}
static bool invert(const D2D1_MATRIX_3X2_F& mm, D2D1_MATRIX_3X2_F& mr) {
    const float* m = (const float*)&mm;
    float* r = (float*)&mr;
    float det = m[0] * m[3] - m[1] * m[2];
    if (det > -1e-12f && det < 1e-12f) return false;
    r[0] = m[3] / det;
    r[1] = -m[1] / det;
    r[2] = -m[2] / det;
    r[3] = m[0] / det;
    r[4] = (m[2] * m[5] - m[3] * m[4]) / det;
    r[5] = (m[1] * m[4] - m[0] * m[5]) / det;
    return true;
}

static void WINAPI push_layer(ID2D1DeviceContext* ctx, const D2D1_LAYER_PARAMETERS1* p, ID2D1Layer*) {
    Layer l{ctx, nullptr, nullptr, *p, {}};
    D2D1_SIZE_U size;
    D2D1_BITMAP_PROPERTIES1 bp{};
    bp.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
    ID2D1DeviceContext_GetDpi(ctx, &bp.dpiX, &bp.dpiY);
    ID2D1DeviceContext_GetTransform(ctx, &l.world);
    ID2D1DeviceContext_GetTarget(ctx, &l.target);
    ctx->lpVtbl->GetPixelSize(ctx, &size);
    // ponytail: a bitmap the size of the target per layer, made and dropped each time. Cut it to
    // the mask's bounds or pool it if layer-heavy editors turn out slow.
    if (l.target && SUCCEEDED(ID2D1DeviceContext_CreateBitmap(ctx, size, nullptr, 0, &bp, &l.content))) {
        ID2D1DeviceContext_SetTarget(ctx, (ID2D1Image*)l.content);
        ID2D1DeviceContext_Clear(ctx, nullptr); // within the clips in force, the only part Pop can show
    }
    if (l.p.geometricMask) ID2D1Geometry_AddRef(l.p.geometricMask);
    if (l.p.opacityBrush) ID2D1Brush_AddRef(l.p.opacityBrush);
    std::lock_guard<std::mutex> lock(g_layers_mtx);
    g_layers.push_back(l);
}
static_assert(sizeof(D2D1_LAYER_PARAMETERS) == sizeof(D2D1_LAYER_PARAMETERS1), "the two differ only in the type of their last flags field");
static void WINAPI push_layer_old(ID2D1DeviceContext* ctx, const D2D1_LAYER_PARAMETERS* p, ID2D1Layer* layer) {
    push_layer(ctx, (const D2D1_LAYER_PARAMETERS1*)p, layer);
}

static void WINAPI pop_layer(ID2D1DeviceContext* ctx) {
    Layer l{};
    {
        std::lock_guard<std::mutex> lock(g_layers_mtx);
        size_t k = g_layers.size();
        while (k && g_layers[k - 1].ctx != ctx) k--;
        if (!k) return;
        l = g_layers[k - 1];
        g_layers.erase(g_layers.begin() + (k - 1));
    }
    if (l.content) {
        ID2D1DeviceContext_SetTarget(ctx, l.target);
        ID2D1Geometry* shape = l.p.geometricMask;
        ID2D1RectangleGeometry* rect = nullptr;
        if (!shape) { // no mask: everything inside the content bounds, which are usually infinite
            D2D1_RECT_F r = l.p.contentBounds;
            for (float* v : {&r.left, &r.top, &r.right, &r.bottom}) *v = *v < -1e6f ? -1e6f : *v > 1e6f ? 1e6f : *v;
            ID2D1Factory* f = nullptr;
            ID2D1DeviceContext_GetFactory(ctx, &f);
            if (f && SUCCEEDED(ID2D1Factory_CreateRectangleGeometry(f, &r, &rect))) shape = (ID2D1Geometry*)rect;
            if (f) ID2D1Factory_Release(f);
        }
        // The layer's pixels belong where they were drawn, so the brush undoes the transform the shape needs.
        // (Parentheses around the method: its name doubles as a macro in the headers.)
        D2D1_MATRIX_3X2_F now, xf = l.p.geometricMask ? mul(l.p.maskTransform, l.world) : l.world;
        D2D1_BRUSH_PROPERTIES props{};
        props.opacity = l.p.opacity;
        D2D1_BITMAP_BRUSH_PROPERTIES tile{D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR};
        ID2D1BitmapBrush* brush = nullptr;
        if (shape && invert(xf, props.transform)
            && SUCCEEDED((ctx->lpVtbl->ID2D1RenderTarget_CreateBitmapBrush)(ctx, (ID2D1Bitmap*)l.content, &tile, &props, &brush))) {
            D2D1_ANTIALIAS_MODE aa = ID2D1DeviceContext_GetAntialiasMode(ctx);
            ID2D1DeviceContext_GetTransform(ctx, &now);
            ID2D1DeviceContext_SetTransform(ctx, &xf);
            ID2D1DeviceContext_SetAntialiasMode(ctx, l.p.maskAntialiasMode);
            ID2D1DeviceContext_FillGeometry(ctx, shape, (ID2D1Brush*)brush, l.p.opacityBrush);
            ID2D1DeviceContext_SetAntialiasMode(ctx, aa);
            ID2D1DeviceContext_SetTransform(ctx, &now);
            ID2D1BitmapBrush_Release(brush);
        }
        if (rect) ID2D1RectangleGeometry_Release(rect);
        ID2D1Bitmap1_Release(l.content);
    }
    if (l.target) ID2D1Image_Release(l.target);
    if (l.p.geometricMask) ID2D1Geometry_Release(l.p.geometricMask);
    if (l.p.opacityBrush) ID2D1Brush_Release(l.p.opacityBrush);
}

// Every device context shares one vtable; any Direct3D 11 device gets us a context to reach it.
static void fix_layers(IUnknown* d3d_device) {
    static bool done;
    if (done) return;
    done = true;
    HMODULE d2d1 = GetModuleHandleA("d2d1.dll");
    auto create = d2d1 ? (HRESULT (WINAPI*)(IDXGIDevice*, const D2D1_CREATION_PROPERTIES*, ID2D1Device**))GetProcAddress(d2d1, "D2D1CreateDevice") : nullptr;
    IDXGIDevice* dxgi = nullptr;
    ID2D1Device* dev = nullptr;
    ID2D1DeviceContext* ctx = nullptr;
    ID2D1Bitmap1* bmp = nullptr;
    if (create && SUCCEEDED(IUnknown_QueryInterface(d3d_device, IID_IDXGIDevice, (void**)&dxgi)) && SUCCEEDED(create(dxgi, nullptr, &dev))
        && SUCCEEDED(ID2D1Device_CreateDeviceContext(dev, D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &ctx))) {
        D2D1_BITMAP_PROPERTIES1 bp{};
        bp.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        bp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
        bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
        D2D1_LAYER_PARAMETERS1 lp{};
        lp.contentBounds = {-1e6f, -1e6f, 1e6f, 1e6f};
        *(float*)&lp.maskTransform = ((float*)&lp.maskTransform)[3] = lp.opacity = 1;
        // Only where they are missing: a real layer left open makes EndDraw fail, the stub never notices.
        if (SUCCEEDED(ID2D1DeviceContext_CreateBitmap(ctx, (D2D1_SIZE_U{1, 1}), nullptr, 0, &bp, &bmp))) {
            ID2D1DeviceContext_SetTarget(ctx, (ID2D1Image*)bmp);
            ID2D1DeviceContext_BeginDraw(ctx);
            ID2D1DeviceContext_PushLayer(ctx, &lp, nullptr);
            if (ID2D1DeviceContext_EndDraw(ctx, nullptr, nullptr) == S_OK) {
                void *push = (void*)push_layer, *push_old = (void*)push_layer_old, *pop = (void*)pop_layer;
                poke((void*)&ctx->lpVtbl->PushLayer, &push, sizeof push);
                poke((void*)&ctx->lpVtbl->ID2D1RenderTarget_PushLayer, &push_old, sizeof push_old);
                poke((void*)&ctx->lpVtbl->PopLayer, &pop, sizeof pop);
            }
        }
    }
    if (bmp) ID2D1Bitmap1_Release(bmp);
    if (ctx) ID2D1DeviceContext_Release(ctx);
    if (dev) ID2D1Device_Release(dev);
    if (dxgi) IDXGIDevice_Release(dxgi);
}

// ---- swap chain ----------------------------------------------------------------------------

struct Chain {
    IDXGISwapChain2 iface; // first, so the interface pointer is the object
    LONG rc;
    IDXGIFactory2* factory;
    ID3D11Device* dev;
    DXGI_SWAP_CHAIN_DESC1 desc;
    ID3D11Texture2D* tex;  // "buffer 0", what the plugin draws into
    IDXGISwapChain1* real; // on hwnd; made at the first Present after DirectComposition named the window
    HWND hwnd;
    HANDLE timer;          // the frame latency waitable object: signalled when the next frame may be drawn
};

static HRESULT make_texture(Chain* c) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = c->desc.Width;
    d.Height = c->desc.Height;
    d.MipLevels = d.ArraySize = 1;
    d.Format = c->desc.Format;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    return ID3D11Device_CreateTexture2D(c->dev, &d, nullptr, &c->tex);
}

static void arm(Chain* c, LONGLONG ms) { // relative; 0 would mean "at the year 1601", which is also now
    LARGE_INTEGER due;
    due.QuadPart = -10000 * ms;
    SetWaitableTimer(c->timer, &due, 0, nullptr, nullptr, FALSE);
}

static HRESULT WINAPI chain_qi(IDXGISwapChain2* i, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    for (const IID* k : {&IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIDeviceSubObject, &IID_IDXGISwapChain, &IID_IDXGISwapChain1, &IID_IDXGISwapChain2})
        if (IsEqualGUID(iid, *k)) *out = i;
    if (!*out) return E_NOINTERFACE;
    InterlockedIncrement(&((Chain*)i)->rc);
    return S_OK;
}
static ULONG WINAPI chain_addref(IDXGISwapChain2* i) { return InterlockedIncrement(&((Chain*)i)->rc); }
static ULONG WINAPI chain_release(IDXGISwapChain2* i) {
    Chain* c = (Chain*)i;
    ULONG r = InterlockedDecrement(&c->rc);
    if (r) return r;
    if (c->real) IDXGISwapChain1_Release(c->real);
    if (c->tex) ID3D11Texture2D_Release(c->tex);
    ID3D11Device_Release(c->dev);
    IDXGIFactory2_Release(c->factory);
    CloseHandle(c->timer);
    delete c;
    return 0;
}
static HRESULT WINAPI chain_device(IDXGISwapChain2* i, REFIID iid, void** out) { return ID3D11Device_QueryInterface(((Chain*)i)->dev, iid, out); }
static HRESULT WINAPI chain_buffer(IDXGISwapChain2* i, UINT, REFIID iid, void** out) {
    Chain* c = (Chain*)i;
    return c->tex ? ID3D11Texture2D_QueryInterface(c->tex, iid, out) : E_FAIL;
}
static HRESULT WINAPI chain_desc1(IDXGISwapChain2* i, DXGI_SWAP_CHAIN_DESC1* d) { *d = ((Chain*)i)->desc; return S_OK; }
static HRESULT WINAPI chain_resize(IDXGISwapChain2* i, UINT, UINT w, UINT h, DXGI_FORMAT, UINT) {
    Chain* c = (Chain*)i;
    if (c->tex) ID3D11Texture2D_Release(c->tex);
    c->tex = nullptr;
    c->desc.Width = w;
    c->desc.Height = h;
    if (c->real && FAILED(IDXGISwapChain1_ResizeBuffers(c->real, 0, w, h, DXGI_FORMAT_UNKNOWN, 0))) {
        IDXGISwapChain1_Release(c->real); // Present makes a new one
        c->real = nullptr;
    }
    return make_texture(c);
}

static HRESULT present(Chain* c) {
    if (!c->real && c->hwnd && c->tex) {
        DXGI_SWAP_CHAIN_DESC1 d = c->desc;
        d.BufferCount = 1;
        d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        d.Flags = 0;
        IDXGIFactory2_CreateSwapChainForHwnd(c->factory, (IUnknown*)c->dev, c->hwnd, &d, nullptr, nullptr, &c->real);
    }
    ID3D11Texture2D* back = nullptr;
    if (c->real && c->tex && SUCCEEDED(IDXGISwapChain1_GetBuffer(c->real, 0, IID_ID3D11Texture2D, (void**)&back))) {
        ID3D11DeviceContext* ctx = nullptr;
        ID3D11Device_GetImmediateContext(c->dev, &ctx);
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource*)back, (ID3D11Resource*)c->tex);
        ID3D11DeviceContext_Release(ctx);
        ID3D11Texture2D_Release(back);
        IDXGISwapChain1_Present(c->real, 0, 0);
    }
    arm(c, g_frame_ms); // plugins repaint as soon as this fires, so it sets the frame rate
    return S_OK;
}
static HRESULT WINAPI chain_present(IDXGISwapChain2* i, UINT, UINT) { return present((Chain*)i); }
static HRESULT WINAPI chain_present1(IDXGISwapChain2* i, UINT, UINT, const DXGI_PRESENT_PARAMETERS*) { return present((Chain*)i); }
static HRESULT WINAPI chain_set_latency(IDXGISwapChain2*, UINT) { return S_OK; }
static HANDLE WINAPI chain_waitable(IDXGISwapChain2* i) { // the caller closes what it gets, as on Windows
    HANDLE h = nullptr;
    DuplicateHandle(GetCurrentProcess(), ((Chain*)i)->timer, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return h;
}

static HRESULT WINAPI create_for_composition(IDXGIFactory2* f, IUnknown* device, const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput*, IDXGISwapChain1** out) {
    ID3D11Device* dev = nullptr;
    if (!out) return DXGI_ERROR_INVALID_CALL;
    *out = nullptr;
    if (!device || !desc || !desc->Width || !desc->Height) return DXGI_ERROR_INVALID_CALL;
    if (FAILED(IUnknown_QueryInterface(device, IID_ID3D11Device, (void**)&dev))) return E_NOTIMPL; // Direct3D 12: as before
    fix_layers(device); // whoever asks for one of these draws with Direct2D
    Chain* c = new Chain{{&chain_vtbl}, 1, f, dev, *desc, nullptr, nullptr, nullptr, CreateWaitableTimerW(nullptr, FALSE, nullptr)};
    IDXGIFactory2_AddRef(f);
    HRESULT hr = make_texture(c);
    if (FAILED(hr)) { chain_release(&c->iface); return hr; }
    arm(c, 0); // the first frame may be drawn right away
    *out = (IDXGISwapChain1*)c;
    return S_OK;
}

// ---- DirectComposition ---------------------------------------------------------------------

struct Comp { // a device, a target or a visual
    void* vtbl;
    LONG rc;
    HWND hwnd;      // target: its window. visual: the window of the target it is the root of
    Chain* content; // visual only
};

static Comp* comp_new(void* vtbl) { return new Comp{vtbl, 1, nullptr, nullptr}; }
static HRESULT WINAPI comp_qi(Comp* o, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = IsEqualGUID(iid, IID_IUnknown) ? o : nullptr;
    if (!*out) return E_NOINTERFACE;
    InterlockedIncrement(&o->rc);
    return S_OK;
}
static ULONG WINAPI comp_addref(Comp* o) { return InterlockedIncrement(&o->rc); }
static ULONG WINAPI comp_release(Comp* o) {
    ULONG r = InterlockedDecrement(&o->rc);
    if (r) return r;
    if (o->content) chain_release(&o->content->iface);
    delete o;
    return 0;
}
static void link(Comp* visual) { if (visual->content && visual->hwnd) visual->content->hwnd = visual->hwnd; }

static HRESULT WINAPI device_commit(IDCompositionDevice*) { return S_OK; }
static HRESULT WINAPI device_target(IDCompositionDevice*, HWND hwnd, BOOL, IDCompositionTarget** out) {
    Comp* t = comp_new(&target_vtbl);
    t->hwnd = hwnd;
    *out = (IDCompositionTarget*)t;
    return S_OK;
}
static HRESULT WINAPI device_visual(IDCompositionDevice*, IDCompositionVisual** out) {
    *out = (IDCompositionVisual*)comp_new(&visual_vtbl);
    return S_OK;
}
static HRESULT WINAPI target_set_root(IDCompositionTarget* t, IDCompositionVisual* v) {
    if (!v) return S_OK;
    ((Comp*)v)->hwnd = ((Comp*)t)->hwnd;
    link((Comp*)v);
    return S_OK;
}
static HRESULT WINAPI visual_set_content(IDCompositionVisual* i, IUnknown* content) {
    Comp* v = (Comp*)i;
    Chain* c = content && (void*)content->lpVtbl == (void*)&chain_vtbl ? (Chain*)content : nullptr;
    if (content && !c) return E_NOTIMPL; // a composition surface, or somebody else's swap chain
    if (c) chain_addref(&c->iface);
    if (v->content) chain_release(&v->content->iface);
    v->content = c;
    link(v);
    return S_OK;
}

static HRESULT WINAPI create_dcomp_device(IDXGIDevice*, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!IsEqualGUID(iid, IID_IDCompositionDevice)) return E_NOINTERFACE;
    *out = comp_new(&device_vtbl);
    return S_OK;
}

// ---- installation --------------------------------------------------------------------------

template <class V> static void all_not_impl(V& v) {
    for (size_t k = 0; k < sizeof v / sizeof(void*); k++) ((void**)&v)[k] = (void*)not_impl;
}
template <class V> static void comp_vtbl(V& v) {
    all_not_impl(v);
    void** slot = (void**)&v; // every COM vtable starts with IUnknown
    slot[0] = (void*)comp_qi;
    slot[1] = (void*)comp_addref;
    slot[2] = (void*)comp_release;
}

void fix_composition(HMODULE dxgi) {
    IDXGIFactory2* f = nullptr;
    auto create = (HRESULT (WINAPI*)(REFIID, void**))GetProcAddress(dxgi, "CreateDXGIFactory1");
    if (!create || FAILED(create(IID_IDXGIFactory2, (void**)&f))) return;
    // Only where it is missing. A Wine that grows the real thing keeps it, DirectComposition included.
    if (IDXGIFactory2_CreateSwapChainForComposition(f, nullptr, nullptr, nullptr, nullptr) == E_NOTIMPL) {
        all_not_impl(chain_vtbl);
        chain_vtbl.QueryInterface = chain_qi;
        chain_vtbl.AddRef = chain_addref;
        chain_vtbl.Release = chain_release;
        chain_vtbl.GetDevice = chain_device;
        chain_vtbl.GetBuffer = chain_buffer;
        chain_vtbl.GetDesc1 = chain_desc1;
        chain_vtbl.ResizeBuffers = chain_resize;
        chain_vtbl.Present = chain_present;
        chain_vtbl.Present1 = chain_present1;
        chain_vtbl.SetMaximumFrameLatency = chain_set_latency;
        chain_vtbl.GetFrameLatencyWaitableObject = chain_waitable;
        comp_vtbl(device_vtbl);
        device_vtbl.Commit = device_commit;
        device_vtbl.CreateTargetForHwnd = device_target;
        device_vtbl.CreateVisual = device_visual;
        comp_vtbl(target_vtbl);
        target_vtbl.SetRoot = target_set_root;
        comp_vtbl(visual_vtbl);
        visual_vtbl.SetContent = visual_set_content;

        // Every factory object shares one vtable, so this reaches the plugin's own factory too.
        void* hook = (void*)create_for_composition;
        poke((void*)&f->lpVtbl->CreateSwapChainForComposition, &hook, sizeof hook);
        HMODULE dcomp = LoadLibraryA("dcomp.dll");
        if (void* real = dcomp ? (void*)GetProcAddress(dcomp, "DCompositionCreateDevice") : nullptr) patch_entry(real, (void*)create_dcomp_device);
    }
    IDXGIFactory2_Release(f);
}
