// ghcampos.inc - the camera's place in each car, saved (shared by the four mods; master: FH4VR/dll)
//
// GrayHorizon 2026-12-16 (a user's car view slid around): "keep a list of 'found positions' for the cameras after the first
// time instead of looking for a camera each time ... if that position holds good for 30 seconds or so".
//
// The stable camera starts from wherever the game's camera is at the lock (StabilizeView's snap) and follows it over
// seconds (kStableTau). A lock taken while the game's camera was still moving (fly-in, camera switch) slid the view for
// seconds after the stable camera took over. Now a place the game's camera has held for 30 s is saved under the car's
// media name: [car_camera] in the settings file, up to 8 places per car (cockpit, dash, hood, bumper, chase near / far
// each get their own). The next lock near a saved place starts there, and follows the game five times slower while it
// stays there. A game camera that settles elsewhere (a game update, another camera setting) drops the saved place, and
// the new place replaces it once it has held for 30 s.
//
// Included in camhook.cpp after g_offF / g_relF / g_filterInit. Uses Log, XrSettingsPath and PlayerCarName.

const char* PlayerCarName();

constexpr int kCamPlaceMax = 8;                       // saved places per car
constexpr float kCamPlaceSaveS[2] = {30.f, 120.f};    // seconds held before a save, and once more later
constexpr float kCamPlaceSlow = 5.f;                  // the filter this much slower at a saved place
constexpr float kCamPlaceStartS = 3.f;                // the stable camera takes over after this (kStableDelayMs)

struct CamPlace { float o[3], fy, fz; int chase; };
struct CamPlaceState {
    char car[48];
    CamPlace p[kCamPlaceMax];
    int n;
    int anchor = -1;       // the saved place this lock follows (-1: none)
    int pull = -1;         // easing the filter to this saved place (the game's camera reached it after the start)
    float nearS;           // seconds the game's camera has sat at saved place 'pull'
    float seedAge = 1e9f;  // seconds since the last snap
    float steady;          // seconds the game's camera has held the filtered place since the snap
    int saves;             // saves since the snap
    bool farCam;
    int said;              // log lines (capped)
} g_cp;

float CamPlaceDist(const float* a, const float* b)
{
    return sqrtf((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}

const char* CamPlaceKind(const CamPlace& c) { return c.chase ? "chase" : "in-car"; }

void CamPlaceLoad(const char* car)
{
    strcpy_s(g_cp.car, car);
    g_cp.n = 0;
    g_cp.anchor = g_cp.pull = -1;
    if (!car[0]) return;
    wchar_t ini[MAX_PATH], key[64], v[1024];
    XrSettingsPath(ini);
    swprintf_s(key, L"%hs", car);
    GetPrivateProfileStringW(L"car_camera", key, L"", v, 1024, ini);
    for (const wchar_t* s = v; *s && g_cp.n < kCamPlaceMax;) {
        CamPlace c{};
        if (swscanf_s(s, L"%d %f %f %f %f %f", &c.chase, &c.o[0], &c.o[1], &c.o[2], &c.fy, &c.fz) == 6 &&
            c.fy * c.fy + c.fz * c.fz > 0.25f)
            g_cp.p[g_cp.n++] = c;
        const wchar_t* e = wcschr(s, L';');
        if (!e) break;
        s = e + 1;
    }
    if (g_cp.n) Log("camera place: %s - %d saved place%s", car, g_cp.n, g_cp.n == 1 ? "" : "s");
}

void CamPlaceWrite()
{
    if (!g_cp.car[0]) return;
    wchar_t ini[MAX_PATH], key[64], v[1024];
    XrSettingsPath(ini);
    swprintf_s(key, L"%hs", g_cp.car);
    int len = 0;
    v[0] = 0;
    for (int i = 0; i < g_cp.n; i++) {
        const CamPlace& c = g_cp.p[i];
        int w = swprintf_s(v + len, 1024 - len, L"%ls%d %.3f %.3f %.3f %.4f %.4f", i ? L"; " : L"", c.chase, c.o[0],
                           c.o[1], c.o[2], c.fy, c.fz);
        if (w < 0) break;
        len += w;
    }
    WritePrivateProfileStringW(L"car_camera", key, v, ini);
}

// the saved place nearest o for this kind of camera, or -1 (in the car: 15 cm, chase: 40 cm)
int CamPlaceNear(const float* o, bool farCam)
{
    float best = farCam ? 0.4f : 0.15f;
    int bi = -1;
    for (int i = 0; i < g_cp.n; i++) {
        if ((g_cp.p[i].chase != 0) != farCam) continue;
        float d = CamPlaceDist(o, g_cp.p[i].o);
        if (d < best) best = d, bi = i;
    }
    return bi;
}

// the pitch of saved place c into the filter's rotation (rows: right, up, forward; Q gives the signs)
void CamPlacePitch(const CamPlace& c, const float Q[3][3])
{
    float n = sqrtf(c.fy * c.fy + c.fz * c.fz);
    float fy = c.fy / n, fz = c.fz / n;
    g_relF[2][0] = 0.f, g_relF[2][1] = fy, g_relF[2][2] = fz;
    float sg = fz * Q[1][1] - fy * Q[1][2] < 0.f ? -1.f : 1.f;   // up = (0, fz, -fy), the way the game's up points
    g_relF[1][0] = 0.f, g_relF[1][1] = sg * fz, g_relF[1][2] = -sg * fy;
}

// StabilizeView's snap: the filter starts at the game's camera, or at the saved place it sits at
void CamPlaceSeed(const float* o, const float Q[3][3], bool farCam)
{
    memcpy(g_offF, o, sizeof(g_offF));
    memcpy(g_relF, Q, sizeof(g_relF));
    const char* nm = PlayerCarName();
    if (strcmp(nm, g_cp.car)) CamPlaceLoad(nm);
    g_cp.anchor = g_cp.pull = -1;
    g_cp.nearS = 0.f;
    g_cp.seedAge = 0.f;
    g_cp.steady = 0.f;
    g_cp.saves = 0;
    g_cp.farCam = farCam;
    int i = CamPlaceNear(o, farCam);
    if (i < 0) return;
    const CamPlace& c = g_cp.p[i];
    memcpy(g_offF, c.o, sizeof(g_offF));
    CamPlacePitch(c, Q);
    g_cp.anchor = i;
    if (g_cp.said++ < 100)
        Log("camera place: %s - starts at its saved %s place %.2f %.2f %.2f m (the game's camera %.1f cm from it)",
            g_cp.car, CamPlaceKind(c), c.o[0], c.o[1], c.o[2], CamPlaceDist(o, c.o) * 100.f);
}

// the filter's time constants are multiplied by this
float CamPlaceTauScale() { return g_cp.anchor >= 0 ? kCamPlaceSlow : 1.f; }

// every filtered frame, after the pitch is pinned: o and Q the game's camera in the car this frame
void CamPlaceTrack(const float* o, const float Q[3][3], float dt)
{
    if (dt <= 0.f || dt > 0.5f) return;
    const bool farCam = g_cp.farCam;
    const char* nm = PlayerCarName();
    if (strcmp(nm, g_cp.car)) CamPlaceLoad(nm);   // (the car's name came after the snap)
    g_cp.seedAge += dt;
    if (g_cp.anchor < 0 && g_cp.n) {
        int i = CamPlaceNear(o, farCam);
        if (i >= 0 && g_cp.seedAge < kCamPlaceStartS) {
            // before the stable camera takes over (its name came late, or the fly-in ended): start there at once
            const CamPlace& c = g_cp.p[i];
            memcpy(g_offF, c.o, sizeof(g_offF));
            CamPlacePitch(c, Q);
            g_cp.anchor = i;
            if (g_cp.said++ < 100)
                Log("camera place: %s - at its saved %s place %.2f %.2f %.2f m (%.1f s after the lock)", g_cp.car,
                    CamPlaceKind(c), c.o[0], c.o[1], c.o[2], g_cp.seedAge);
        } else if (i >= 0) {
            // later: the game's camera has sat at a saved place for half a second - the filter eased there in ~0.3 s
            // rather than sliding over 6 s
            if (i != g_cp.pull) g_cp.pull = i, g_cp.nearS = 0.f;
            g_cp.nearS += dt;
            if (g_cp.nearS >= 0.5f) {
                const CamPlace& c = g_cp.p[i];
                float a = 1.f - expf(-dt / 0.3f);
                for (int k = 0; k < 3; k++) g_offF[k] += a * (c.o[k] - g_offF[k]);
                if (CamPlaceDist(g_offF, c.o) < 0.005f) {
                    memcpy(g_offF, c.o, sizeof(g_offF));
                    CamPlacePitch(c, Q);
                    g_cp.anchor = i;
                    g_cp.pull = -1;
                    if (g_cp.said++ < 100)
                        Log("camera place: %s - eased to its saved %s place %.2f %.2f %.2f m", g_cp.car, CamPlaceKind(c),
                            c.o[0], c.o[1], c.o[2]);
                }
            }
        } else {
            g_cp.pull = -1;
        }
    }
    if (g_cp.anchor >= 0) {
        // the game's camera settled somewhere else (followed five times slower): the saved place no longer holds
        const CamPlace& c = g_cp.p[g_cp.anchor];
        float d = CamPlaceDist(g_offF, c.o);
        if (d > (farCam ? 0.15f : 0.03f)) {
            if (g_cp.said++ < 100)
                Log("camera place: %s - the game's camera left the saved %s place (%.1f cm) - following it", g_cp.car,
                    CamPlaceKind(c), d * 100.f);
            g_cp.anchor = -1;
            g_cp.steady = 0.f;
        }
    }
    // held: the game's camera within 5 cm (chase 30 cm) of the filtered place, after the start
    if (g_cp.seedAge >= kCamPlaceStartS && g_cp.pull < 0 && CamPlaceDist(o, g_offF) < (farCam ? 0.3f : 0.05f))
        g_cp.steady += dt;
    if (!g_cp.car[0] || g_cp.saves >= 2 || g_cp.steady < kCamPlaceSaveS[g_cp.saves]) return;
    g_cp.saves++;
    CamPlace c{};
    memcpy(c.o, g_offF, sizeof(c.o));
    c.fy = g_relF[2][1], c.fz = g_relF[2][2];
    c.chase = farCam ? 1 : 0;
    int i = g_cp.anchor >= 0 ? g_cp.anchor : CamPlaceNear(c.o, farCam);
    if (i >= 0) {
        const CamPlace& s = g_cp.p[i];
        if (CamPlaceDist(s.o, c.o) < 0.01f && fabsf(s.fy - c.fy) < 0.009f) {   // (the same: within 1 cm, 0.5 deg)
            g_cp.anchor = i;
            return;
        }
        g_cp.p[i] = c;
    } else {
        if (g_cp.n == kCamPlaceMax) {   // full: the oldest goes
            memmove(g_cp.p, g_cp.p + 1, sizeof(CamPlace) * (kCamPlaceMax - 1));
            g_cp.n--;
            if (g_cp.pull >= 0) g_cp.pull--;
        }
        i = g_cp.n++;
        g_cp.p[i] = c;
    }
    g_cp.anchor = i;
    CamPlaceWrite();
    Log("camera place: %s - %s place %.2f %.2f %.2f m, pitch %.1f deg saved (held %.0f s, %d saved for this car)",
        g_cp.car, CamPlaceKind(c), c.o[0], c.o[1], c.o[2], atan2f(c.fy, c.fz) * 57.29578f, g_cp.steady, g_cp.n);
}
