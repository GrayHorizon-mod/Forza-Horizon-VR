// menupreview.cpp - draws the in-headset menu's pages to PNG files with ghmenudraw.inc, so its look can be worked on at
// the desk (2026-12-11). Build and run: menupreview.bat; the pictures go to menupreview\*.png, laid over a dim
// background the way the headset shows the panel over the game.
#include <windows.h>
#include <wincodec.h>
#include <cstdint>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>
#include "ghlang.h"
#include "ghmenudraw.inc"
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

int W = 1024, H = 896;   // (the sidebar pages: 1344 x 760 - a wider, lower panel)

bool SavePng(const wchar_t* path, const std::vector<uint32_t>& bgra, int w, int h)
{
    IWICImagingFactory* f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    IWICStream* s = nullptr;
    IWICBitmapEncoder* e = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    bool ok = SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path, GENERIC_WRITE)) &&
              SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &e)) && SUCCEEDED(e->Initialize(s, WICBitmapEncoderNoCache)) &&
              SUCCEEDED(e->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h));
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    ok = ok && SUCCEEDED(fr->SetPixelFormat(&fmt)) &&
         SUCCEEDED(fr->WritePixels(h, w * 4, UINT(bgra.size() * 4), (BYTE*)bgra.data())) && SUCCEEDED(fr->Commit()) && SUCCEEDED(e->Commit());
    if (fr) fr->Release();
    if (e) e->Release();
    if (s) s->Release();
    f->Release();
    return ok;
}

void Page(const wchar_t* name, const std::string& text)
{
    std::vector<uint32_t> menu(size_t(W) * H);
    if (!GhMenuDraw(text.c_str(), (uint8_t*)menu.data(), W * 4, W, H, false)) {   // BGRA, like the PNG
        wprintf(L"%s: draw failed\n", name);
        return;
    }
    // over a dim "game" background: a vertical gradient, premultiplied over
    const int M = 40, OW = W + 2 * M, OH = H + 2 * M;
    std::vector<uint32_t> out(size_t(OW) * OH);
    for (int y = 0; y < OH; y++)
        for (int x = 0; x < OW; x++) {
            float t = float(y) / OH;
            int br = int(46 - 24 * t + 8 * sinf(x * 0.01f)), bg = int(54 - 26 * t + 6 * sinf(x * 0.013f)), bb = int(62 - 24 * t);
            int mx = x - M, my = y - M;
            if (mx >= 0 && mx < W && my >= 0 && my < H) {
                uint32_t p = menu[my * W + mx];
                int a = p >> 24;
                br = (p >> 16 & 255) + br * (255 - a) / 255;
                bg = (p >> 8 & 255) + bg * (255 - a) / 255;
                bb = (p & 255) + bb * (255 - a) / 255;
            }
            out[y * OW + x] = 0xFF000000u | uint32_t(br) << 16 | uint32_t(bg) << 8 | uint32_t(bb);
        }
    std::wstring path = std::wstring(L"menupreview\\") + name + L".png";
    wprintf(L"%s: %s\n", name, SavePng(path.c_str(), out, OW, OH) ? L"ok" : L"save failed");
}

int main()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    CreateDirectoryW(L"menupreview", nullptr);
    const char* navMain = "\n~Up / down: choose  -  Left / right: change  -  Back: close";
    const char* nav = "\n~Up / down: choose  -  Left / right: change  -  Back: back";
    Page(L"1-main", std::string("GrayHorizon FH6-1.0.8") +
                        "\n>Recenter\n Seat forward / back\t<  +13 cm  >\n Seat up / down\t<  +0 cm  >\n Speedometer\ton\n Hide HUD\toff"
                        "\n Adjust HUD\t\xE2\x80\xBA\n Screenshot\n Video\t\xE2\x80\xBA\n Exposure (saved per car)\t<  -0.25 stops  >" + navMain);
    Page(L"2-main-update", std::string("GrayHorizon FH6-1.0.8 - Update Available") +
                               "\n Recenter\n>Seat forward / back\t<  +13 cm  >\n Seat up / down\t<  +0 cm  >\n Speedometer\ton\n Hide HUD\toff"
                               "\n Adjust HUD\t\xE2\x80\xBA\n Screenshot\n Video\t\xE2\x80\xBA" + navMain);
    Page(L"3-video", std::string("Video") +
                         "\n Resolution & upscaling\t\xE2\x80\xBA\n Frame rate readout\toff\n Performance display\toff\n>Stable camera\ton"
                         "\n Foveated rendering\tBalanced\n Exposure (global)\t<  0  >\n Half rate\toff\n Flat view\toff"
                         "\n Flat screen size\t<  0  >\n Menu size\t<  +2  >" + nav);
    Page(L"4-resolution", std::string("Video: Resolution & upscaling") +
                              "\n Learning mode\t\xE2\x80\xBA\n Size per eye\t<  100%  >  2016x2224\n>Upscaler\t<  DLSS  >\n DLSS preset\t<  K  >"
                              "\n Scale preset\t<  Quality  >\n Render scale\t<  67%  >  1344x1482\n Sharpness\t<  0.3  >"
                              "\n Trim\t5 / 3 / 4 / 6%  \xE2\x80\xBA" + nav);
    Page(L"5-hud", std::string("Adjust HUD: Speedometer") +
                       "\n Element\t<  Speedometer  >\n On / off\ton\n>Move it\tarrows move it\n Distance\t<  nearer / farther  >"
                       "\n Size\t<  smaller / larger  >\n Opacity\t<  85%  >\n Background\t<  40%  >\n Capture area\t\xE2\x80\xBA"
                       "\n Save as the default for all cars" + nav);
    Page(L"6-learn", std::string("Learning mode: set these first, then start") +
                         "\n Trim\t5 / 3 / 4 / 6%  \xE2\x80\xBA\n Upscaler\t<  DLSS  >\n>Learning\tEnter: start"
                         "\n Full rate\t2016x2224 at 72%  (in use)\n Half rate + frame gen\t2016x2224 at 94%  -  Enter: use"
                         "\n Welcome & setup guide" + nav);
    // the welcome pages (2026-12-11, GrayHorizon's wording), as FH6's MenuWelcomeText builds them
    const char* wNav = "\n~Up / down: choose  -  Enter: select  -  Back: close";
    const char* wNavB = "\n~Up / down: choose  -  Left / right: change  -  Back: back";
    Page(L"w1-welcome", std::string("Welcome to GrayHorizon!") +
                            "\n|We detected a new headset. Three quick steps will dial in the sharpest picture your PC can smoothly run:\n|"
                            "\n|1. **Trim the hidden** edges of the screen\n|2. **Pick an upscaler** for your graphics card"
                            "\n|3. Take a short test drive so the mod can tune itself\n|" "\n>Start\n Skip for now" + wNav);
    Page(L"w2-trim", std::string("Step 1 of 3: Trim  -  each eye 2016x2224") +
                         "\n|Your headset lenses hide the very edges of the screen, so there's no reason to render them. Every percent you trim is free performance."
                         "\n|Look straight ahead\xE2\x80\x94" "the **yellow border** shows what gets cut. Raise **Top** until the yellow just enters your view, "
                         "then back it off one step. Repeat for **Bottom**, **Nose side**, and **Outer side**.\n|"
                         "\n>Top\t<  5%  >\n Bottom\t<  3%  >\n Nose side\t<  4%  >\n Outer side\t<  6%  >\n \aApply (game will pause)\n Next" + wNavB);
    Page(L"w3-upscaler", std::string("Step 2 of 3: Upscaler") +
                             "\n|Rendering at a smaller size and upscaling gives you a sharper image at a smoother frame rate.\n|"
                             "\n|\xE2\x80\xA2  **DLSS**: Best quality on NVIDIA RTX cards\n|\xE2\x80\xA2  **FSR**: Works well on any graphics card"
                             "\n|\xE2\x80\xA2  **Off**: Native resolution (needs a very fast GPU; unlocks TAA anti-aliasing below)\n|"
                             "\n|Changes apply right away, so the view may hitch for a moment.\n|"
                             "\n>Upscaler\t<  DLSS  >\n Next" + wNavB);
    Page(L"w3b-foveated", std::string("Step 3 of 4: Foveated rendering") +
                              "\n|Renders the edges of each eye's view at lower resolution\xE2\x80\x94where lens blur is already strongest\xE2\x80\x94"
                              "and puts the saved GPU power toward sharper visuals.\n|"
                              "\n|\xE2\x80\xA2  **Off**: Full detail across the whole view"
                              "\n|\xE2\x80\xA2  **Quality**: Full detail out to 40\xC2\xB0 from center (recommended)"
                              "\n|\xE2\x80\xA2  **Balanced**: Full detail out to 30\xC2\xB0 from center"
                              "\n|\xE2\x80\xA2  **Performance**: Full detail out to 22\xC2\xB0 from center; fastest frame rates\n|"
                              "\n|Cycle through the options while glancing toward the edges, and pick the lowest setting that still looks sharp. "
                              "Learning Mode will calibrate the image to match.\n|"
                              "\n>Foveated rendering\t<  Quality  >\n Next" + wNavB);
    Page(L"w4-learning", std::string("Step 3 of 3: Learning mode") +
                             "\n|Just drive as you normally would. GrayHorizon will test a few resolutions\xE2\x80\x94" "plus full frame rate vs. half rate "
                             "with frame generation\xE2\x80\x94" "for about 3 minutes each, then keep the best match for your PC."
                             "\n|Expect the sharpness to shift between drives while it tests. You can tweak anything later under **Graphics** or "
                             "**System > Learning mode**.\n|" "\n>Start learning mode\n Later" + "\n~Up / down: choose  -  Enter: select  -  Back: back");
    const std::string doneWords = std::string("Learning mode is done!") +
        "\n|Your PC can run the game two ways. Both are ready \xE2\x80\x94 pick whichever looks and feels better to you:"
        "\n|**SMOOTH (Full Rate):** The game draws every frame. Motion feels the most natural, though the image is a bit softer."
        "\n|**SHARP (Half Rate + Frame Gen):** The game draws every other frame and GrayHorizon generates the ones in between. "
        "You get a much sharper image, though fast-moving objects, road markers, and windshield cracks can shimmer or pulse. "
        "(Tip: Turn vehicle damage off in the game's Difficulty settings to prevent windshield cracks.)";
    const char* when = " Changes take effect the next time you pause, and you can switch anytime under Video > Resolution & upscaling > Learning mode.\n|";
    const char* doneRows = "\n Smooth  (full rate)\tHeadset 5696x7560  -  render scale 67%\vEnter: use\n>Sharp  (half rate + frame gen)\tHeadset 5696x7576  -  render scale 100%\vrecommended  -  in use";
    Page(L"8-done", doneWords + "\n|We picked **Smooth** for you." + when + doneRows + nav);
    Page(L"8b-done-sharp", doneWords + "\n|We picked **Sharp** for you: on your PC, Smooth needs a much softer picture." + when + doneRows + nav);
    Page(L"9-trim", std::string("Video: Trim  -  each eye 2016x2224") +
                        "\n Top\t<  5%  >\n>Bottom\t<  3%  >\n Nose side\t<  4%  >\n Outer side\t<  6%  >\n \aApply\t" + nav);

    // ---- the sidebar layout, as FH6's menu builds it (2026-12-11: Cockpit / HUD / View / Graphics / System)
    W = 1344, H = 896;
    const std::string head = "GrayHorizon FH6-1.0.8\n^Car: aud_rs4_06";
    auto cats = [](int open, bool sideFocus) {
        static const char* names[5] = {"\xEE\xA0\x84" "Cockpit", "\xEE\x9F\xB4" "Adjust HUD", "\xEE\x9C\xA2" "View", "\xEE\x9E\x90" "Graphics",
                                       "\xEE\x9C\x93" "System"};
        std::string s;
        for (int i = 0; i < 5; i++) s += std::string("\n=") + (i == open ? (sideFocus ? ">" : "*") : " ") + names[i];
        return s;
    };
    const char* rowNav = "\n~Up / down: choose  -  Left / right: change  -  Back: categories";
    const char* enterNav = "\n~Up / down: choose  -  Enter: select  -  Back: categories";
    const char* catNav = "\n~Up / down: category  -  Enter or right: open  -  Back: close";
    Page(L"c0-categories", head + cats(0, true) +
                               "\n>Recenter\n Seat forward / back\t<  +13 cm  >\n Seat up / down\t<  +0 cm  >\n Speedometer\ton\n Hide HUD\toff" + catNav);
    Page(L"c1-cockpit", head + cats(0, false) +
                            "\n Recenter\n>Seat forward / back\t<  +13 cm  >\n Seat up / down\t<  +0 cm  >\n Speedometer\ton\n Hide HUD\toff" + rowNav);
    Page(L"c2-hud", head + cats(1, false) +
                        "\n#Adjust HUD: Speedometer\n Element\t<  Speedometer  >\n On / off\ton\n>Move it\n Distance\t<  nearer / farther  >"
                        "\n Size\t<  smaller / larger  >\n Opacity\t\x01" "0.85\x01" "85%\n Background\t\x01" "0.40\x01" "40%"
                        "\n Capture area\t\xE2\x80\xBA\n Save as the default for all cars" + enterNav);
    Page(L"c3-view", head + cats(2, false) +
                         "\n Screenshot\n>Exposure (saved per car)\t<  -0.25 stops  >\n Exposure (global)\t<  0  >\n Stable camera\ton"
                         "\n Flat view\toff\n Flat screen size\t<  0  >\n Menu size\t<  +2  >" + rowNav);
    Page(L"c4-graphics", head + cats(3, false) +
                             "\n Size per eye\t<  100%  >  2016x2224\n Upscaler\t<  DLSS  >\n DLSS preset\t<  K  >\n Scale preset\t<  Quality  >"
                             "\n>Render scale\t\x01" "0.507\x01" "67%  1344x1482\n Sharpness\t\x01" "0.150\x01" "0.3\n Trim\t5 / 3 / 4 / 6%  \xE2\x80\xBA"
                             "\n \aApply\n Foveated rendering\t<  balanced  >\n Run at half frame rate\ton\n Frame generation\ton" + rowNav);
    Page(L"c4b-apply-grey", head + cats(3, false) +
                                "\n Upscaler\t<  DLSS  >\n Render scale\t\x01" "0.507\x01" "67%  1344x1482\n>\aApply\n Foveated rendering\t<  balanced  >" + rowNav);   // (greyed and chosen: the bar stays)
    Page(L"9b-trim-apply-grey", std::string("Trim\n Top\t<  5%  >\n Bottom\t<  3%  >\n>\aApply (game will pause)\n Back") + nav);
    Page(L"c5-system", head + cats(4, false) +
                           "\n#Setup\n Learning mode\t\xE2\x80\xBA\n Welcome & setup guide\t\xE2\x80\xBA"
                           "\n#Displays\n Frame rate readout\toff\n Performance display\toff"
                           "\n#Reset\n Reset seat position\n>Reset exposure\tEnter again to reset\n Reset this car's HUD layout" + enterNav);
    return 0;
}
