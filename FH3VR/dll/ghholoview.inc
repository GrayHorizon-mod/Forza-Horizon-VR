// ghholoview.inc - a second app view for the headset (XR_MSFT_holographic_window_attachment), FH3 only.
//
// 2026-12-02, GitHub #27: Windows Mixed Reality's runtime killed FH3 within 2 s of xrCreateSession (fail-fast, no
// crash report). Inside FH3 (a UWP app) WMR offers XR_MSFT_holographic_window_attachment - it does not to a desktop
// program - so for a Store app it wants a CoreWindow made holographic for the headset. FH3's own window can't be that:
// "You may no longer call IDXGIFactory2::CreateSwapChainForCoreWindow after calling [HolographicSpace.
// CreateForCoreWindow], or vice versa" (Microsoft docs) and FH3 renders to its window with such a swap chain. The
// extension allows a secondary app view instead, so:
//   1. on FH3's main view thread (its dispatcher), CoreApplication.CreateNewView(our view source)
//   2. on the new view's own thread, our IFrameworkView: SetWindow makes the holographic space for its window (where
//      Microsoft's holographic template does it), Run activates the window and pumps its events until the app quits
//   3. xrCreateSession gets that space + window (XrHolographicWindowAttachmentMSFT in the session's next chain)
//   4. ApplicationViewSwitcher.TryShowAsStandaloneAsync(view id) on the main view thread - the session only reaches
//      VISIBLE once that window is shown (OpenXR spec)
// Steps 1 and 4 run on the main view's dispatcher; the waiting is done on the session worker thread (SessionThread),
// never on a UI thread or the game's Present thread.
//
// Needs <windows.applicationmodel.core.h>, <windows.graphics.holographic.h>, <windows.ui.viewmanagement.h>,
// <windows.ui.core.h>, <wrl/implements.h>, <wrl/event.h>, included at the top of xrhook.cpp.

namespace ghhv {
namespace wrl = Microsoft::WRL;
namespace ac = ABI::Windows::ApplicationModel::Core;
namespace uc = ABI::Windows::UI::Core;
namespace hg = ABI::Windows::Graphics::Holographic;
namespace vm = ABI::Windows::UI::ViewManagement;
namespace wf = ABI::Windows::Foundation;
using wrl::Wrappers::HStringReference;

wrl::ComPtr<uc::ICoreWindow> g_holoWindow;            // the headset view's window (kept for the session's lifetime)
wrl::ComPtr<hg::IHolographicSpace> g_holoSpace;       // its holographic space
volatile LONG g_holoViewId = -1;
HRESULT g_holoErr = E_PENDING;
HANDLE g_holoReady;                                   // set when the view is ready (or failed)
bool g_holoTest;   // holo_view_test: a plain window is enough (no holographic display here) - the rest still runs

// FtmBase: the dispatcher calls these on its own thread
template <class F>
wrl::ComPtr<uc::IDispatchedHandler> Dispatched(F f)
{
    return wrl::Callback<wrl::Implements<wrl::RuntimeClassFlags<wrl::ClassicCom>, uc::IDispatchedHandler, wrl::FtmBase>>(f);
}

void Ready(HRESULT hr)
{
    g_holoErr = hr;
    if (g_holoReady) SetEvent(g_holoReady);
}

class View : public wrl::RuntimeClass<wrl::RuntimeClassFlags<wrl::WinRt>, ac::IFrameworkView> {
    InspectableClass(L"GrayHorizon.HeadsetView", BaseTrust)
public:
    HRESULT STDMETHODCALLTYPE Initialize(ac::ICoreApplicationView*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetWindow(uc::ICoreWindow* w) override
    {
        wrl::ComPtr<hg::IHolographicSpaceStatics> st;
        HRESULT hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Graphics_Holographic_HolographicSpace).Get(),
                                            IID_PPV_ARGS(&st));
        wrl::ComPtr<hg::IHolographicSpace> sp;
        if (SUCCEEDED(hr)) hr = st->CreateForCoreWindow(w, &sp);
        Log("xr: headset window - holographic space for the new view's window: 0x%08lx (thread %lu)", hr, GetCurrentThreadId());
        if (SUCCEEDED(hr)) {
            g_holoWindow = w;
            g_holoSpace = sp;
        } else if (g_holoTest) {
            g_holoWindow = w;   // (test: carry on with a plain window, so activation, view id and showing get checked)
            Log("xr: holo_view_test - carrying on with a plain window");
        } else {
            Ready(hr);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Load(HSTRING) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Run() override
    {
        if (!g_holoWindow) return S_OK;
        HRESULT hr = g_holoWindow->Activate();
        int id = -1;
        wrl::ComPtr<vm::IApplicationViewStatics2> avs;
        wrl::ComPtr<vm::IApplicationView> av;
        HRESULT hi = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_ViewManagement_ApplicationView).Get(),
                                            IID_PPV_ARGS(&avs));
        if (SUCCEEDED(hi)) hi = avs->GetForCurrentView(&av);
        if (SUCCEEDED(hi)) hi = av->get_Id(&id);
        Log("xr: headset window - activated 0x%08lx, view id %d (0x%08lx)", hr, id, hi);
        g_holoViewId = id;
        Ready(SUCCEEDED(hr) && SUCCEEDED(hi) ? S_OK : FAILED(hr) ? hr : hi);
        wrl::ComPtr<uc::ICoreDispatcher> d;
        if (SUCCEEDED(g_holoWindow->get_Dispatcher(&d)))
            d->ProcessEvents(uc::CoreProcessEventsOption_ProcessUntilQuit);   // the view's event loop, until FH3 quits
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Uninitialize() override { return S_OK; }
};

class Source : public wrl::RuntimeClass<wrl::RuntimeClassFlags<wrl::WinRt>, ac::IFrameworkViewSource> {
    InspectableClass(L"GrayHorizon.HeadsetViewSource", BaseTrust)
public:
    HRESULT STDMETHODCALLTYPE CreateView(ac::IFrameworkView** v) override
    {
        *v = wrl::Make<View>().Detach();
        return *v ? S_OK : E_OUTOFMEMORY;
    }
};

// FH3's main view dispatcher
HRESULT MainDispatcher(wrl::ComPtr<uc::ICoreDispatcher>& d)
{
    wrl::ComPtr<ac::ICoreImmersiveApplication> app;
    HRESULT hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_ApplicationModel_Core_CoreApplication).Get(),
                                        IID_PPV_ARGS(&app));
    wrl::ComPtr<ac::ICoreApplicationView> main;
    wrl::ComPtr<uc::ICoreWindow> mw;
    if (SUCCEEDED(hr)) hr = app->get_MainView(&main);
    if (SUCCEEDED(hr)) hr = main->get_CoreWindow(&mw);
    if (SUCCEEDED(hr)) hr = mw->get_Dispatcher(&d);
    return hr;
}
}   // namespace ghhv

// Make the headset view (steps 1-2). From the session worker thread (MTA); waits up to 10 s. True: g_holoSpace/g_holoWindow set.
static bool GhHoloViewCreate(bool test = false)
{
    using namespace ghhv;
    if (g_holoWindow && (g_holoSpace || test)) return true;   // made on an earlier start this run
    if (!g_holoReady) g_holoReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ResetEvent(g_holoReady);
    g_holoErr = E_PENDING;
    g_holoTest = test;
    {   // what Windows says about holographic displays here (for the log)
        wrl::ComPtr<hg::IHolographicSpaceStatics2> st2;
        boolean sup = false, avail = false;
        HRESULT hs = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Graphics_Holographic_HolographicSpace).Get(),
                                            IID_PPV_ARGS(&st2));
        if (SUCCEEDED(hs)) st2->get_IsSupported(&sup), st2->get_IsAvailable(&avail);
        Log("xr: headset window - holographic display supported %d, available %d (0x%08lx)", int(sup), int(avail), hs);
    }
    wrl::ComPtr<uc::ICoreDispatcher> d;
    HRESULT hr = MainDispatcher(d);
    wrl::ComPtr<ac::ICoreImmersiveApplication3> app3;
    if (SUCCEEDED(hr))
        hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_ApplicationModel_Core_CoreApplication).Get(),
                                    IID_PPV_ARGS(&app3));
    if (FAILED(hr)) {
        Log("xr: headset window - FH3's main view / CoreApplication not reachable: 0x%08lx", hr);
        return false;
    }
    auto h = Dispatched([app3]() -> HRESULT {
        wrl::ComPtr<ac::ICoreApplicationView> v;
        wrl::ComPtr<ac::IFrameworkViewSource> src = wrl::Make<Source>();
        HRESULT r = src ? app3->CreateNewViewWithViewSource(src.Get(), &v) : E_OUTOFMEMORY;
        Log("xr: headset window - new app view (on FH3's main view thread %lu): 0x%08lx", GetCurrentThreadId(), r);
        if (FAILED(r)) Ready(r);
        return S_OK;
    });
    wrl::ComPtr<wf::IAsyncAction> act;
    hr = h ? d->RunAsync(uc::CoreDispatcherPriority_Normal, h.Get(), &act) : E_OUTOFMEMORY;
    if (FAILED(hr)) {
        Log("xr: headset window - cannot queue the work on FH3's main view thread: 0x%08lx", hr);
        return false;
    }
    if (WaitForSingleObject(g_holoReady, 10000) != WAIT_OBJECT_0) {
        Log("xr: headset window - not ready after 10 s");
        return false;
    }
    if (FAILED(g_holoErr) || (!g_holoSpace && !test) || !g_holoWindow) {
        Log("xr: headset window - failed: 0x%08lx", g_holoErr);
        return false;
    }
    return true;
}

// Show it (step 4), on FH3's main view thread; the answer is logged when it comes
static void GhHoloViewShow()
{
    using namespace ghhv;
    int id = g_holoViewId;
    wrl::ComPtr<uc::ICoreDispatcher> d;
    HRESULT hr = MainDispatcher(d);
    auto h = Dispatched([id]() -> HRESULT {
        wrl::ComPtr<vm::IApplicationViewSwitcherStatics> sw;
        HRESULT r = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_ViewManagement_ApplicationViewSwitcher).Get(),
                                           IID_PPV_ARGS(&sw));
        wrl::ComPtr<wf::IAsyncOperation<bool>> op;
        if (SUCCEEDED(r)) r = sw->TryShowAsStandaloneAsync(id, &op);
        Log("xr: headset window - show view %d as standalone: 0x%08lx", id, r);
        if (SUCCEEDED(r) && op) {
            auto done = wrl::Callback<wrl::Implements<wrl::RuntimeClassFlags<wrl::ClassicCom>,
                                                      wf::IAsyncOperationCompletedHandler<bool>, wrl::FtmBase>>(
                [](wf::IAsyncOperation<bool>* o, wf::AsyncStatus s) -> HRESULT {
                    boolean shown = false;
                    if (s == wf::AsyncStatus::Completed) o->GetResults(&shown);
                    Log("xr: headset window - shown: %d (status %d)", int(shown), int(s));
                    return S_OK;
                });
            if (done) op->put_Completed(done.Get());
        }
        return S_OK;
    });
    wrl::ComPtr<wf::IAsyncAction> act;
    if (SUCCEEDED(hr)) hr = h ? d->RunAsync(uc::CoreDispatcherPriority_Normal, h.Get(), &act) : E_OUTOFMEMORY;
    if (FAILED(hr)) Log("xr: headset window - cannot queue the show on FH3's main view thread: 0x%08lx", hr);
}
