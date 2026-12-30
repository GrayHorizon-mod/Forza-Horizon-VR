// ghocscan.inc - the other-cars scan, shared by the GrayHorizon mods (identical copy in each project).
// Lists the game's car presentation objects within 400 m of the eye, every 2 s, for the other cars' motion vectors.
//
// The including file defines, before the #include:
//   kOcList, g_ocList[kOcList], g_ocListN, g_ocLock   the list the game thread reads
//   GH_OC_ALIGN                                       16 (FH5, FH6) or 8 (FH3, FH4): how the car objects are aligned
//   Log(fmt, ...)
// and calls OcTick(eye, now, vt0, vt1) from its worker loop while driving in VR (it keeps its own 2 s pace).
// A car object: vt0 at +0, vt1 at +16, the 4x4 matrix at +48; 112 bytes in all.
//
// Issue #15 (2026-11-05): reading all of the game's memory every 2 s cost ~40% of a core on an i7-12700KF (~25%
// on a 9950X3D). Listing the memory (VirtualQuery) is cheap; reading it is not. So a quick pass reads only
//  - 1 MB either side of each car seen last pass (the game pools its cars in a few huge heaps), and
//  - memory that was not in the last listing at all. The listing is kept as merged address ranges, because the
//    heaps commit and free pages inside big reservations and the same memory keeps turning up split or merged.
// A full pass reads everything: the first one of a drive, after the eye jumps > 500 m (fast travel, race start),
// when the car count halves, and every 30 s. FH6 measured on GrayHorizon's PC: quick ~110 MB / ~80 ms, full ~5.5 GB /
// ~530 ms, ~5.5% of a core in all.
// Worker thread only.

#ifndef GH_OC_ALIGN
#define GH_OC_ALIGN 16
#endif

// A full pass at least this often (ms). Spike 2026-11-15: at 30 s the quick passes missed most new cars until the
// next full pass (the list jumped up every 30 s in the log) - a car without its own motion flickers at half rate.
static ULONGLONG g_ocFullMs = 6000;
struct OcWin { uintptr_t lo, hi; };
static std::vector<OcWin> g_ocSeen;   // last listing as merged address ranges, sorted
static std::vector<OcWin> g_ocWin;    // read windows around the cars, sorted, merged
struct OcPassInfo { bool full; int regions, read; size_t readKB, newRegions, newKB, windows; };
constexpr uintptr_t kOcWinPad = 1u << 20;
constexpr uintptr_t kOcObj = 112;                       // bytes from vt0 to the end of the matrix
constexpr uintptr_t kOcEdge = kOcObj - GH_OC_ALIGN;     // see the new-piece read below

// [q, q + cnt qwords): car objects within 400 m go to out (room left), *seen = car objects at any distance,
// hit[] = their addresses (up to hitRoom), for the read windows.
static int OcScanRegion(const uintptr_t* q, size_t cnt, uintptr_t v0, uintptr_t v1, const double* eye,
                        uintptr_t* out, int room, int* seen, uintptr_t* hit, int hitRoom)
{
    int n = 0, s = 0;
    __try {
        for (size_t i = 0; i + 14 <= cnt; i += GH_OC_ALIGN / 8) {
            if (q[i] != v0 || q[i + 2] != v1) continue;
            if (s < hitRoom) hit[s] = reinterpret_cast<uintptr_t>(q + i);
            s++;
            const float* X = reinterpret_cast<const float*>(q + i + 6);
            if (n >= room) continue;
            if (!(fabs(X[12] - eye[0]) < 400.0 && fabs(X[13] - eye[1]) < 400.0 && fabs(X[14] - eye[2]) < 400.0)) continue;
            out[n++] = reinterpret_cast<uintptr_t>(q + i + 6);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    *seen = s;
    return n;
}

static void OcMerge(std::vector<OcWin>& v)
{
    std::sort(v.begin(), v.end(), [](const OcWin& x, const OcWin& y) { return x.lo < y.lo; });
    size_t m = 0;
    for (size_t i = 0; i < v.size(); i++) {
        if (m && v[i].lo <= v[m - 1].hi) v[m - 1].hi = v[i].hi > v[m - 1].hi ? v[i].hi : v[m - 1].hi;
        else v[m++] = v[i];
    }
    v.resize(m);
}

static int ScanAllCars(const double* eye, uintptr_t* out, int max, bool full, OcPassInfo* info, uintptr_t v0, uintptr_t v1)
{
    int n = 0;
    *info = OcPassInfo{full, 0, 0, 0, 0, 0, 0};
    if (!v0) return 0;
    if (g_ocSeen.empty()) full = info->full = true;
    std::vector<OcWin> seen, wins;
    seen.reserve(g_ocSeen.size() + 256);
    size_t sinceYield = 0, readBytes = 0;
    static uintptr_t hit[512];
    // read [lo, hi) of the region [base, end) (objects wholly inside count); car hits become next pass's
    // windows, clipped to the region
    auto readRange = [&](uintptr_t lo, uintptr_t hi, uintptr_t base, uintptr_t end) {
        lo &= ~uintptr_t(GH_OC_ALIGN - 1);
        if (lo < base) lo = base;
        if (hi > end) hi = end;
        if (hi <= lo || hi - lo < kOcObj) return;
        int s = 0;
        n += OcScanRegion(reinterpret_cast<const uintptr_t*>(lo), (hi - lo) / 8, v0, v1, eye, out + n, max - n, &s, hit, 512);
        for (int k = 0; k < s && k < 512; k++) {
            uintptr_t wl = hit[k] - base > kOcWinPad ? hit[k] - kOcWinPad : base;
            uintptr_t wh = end - hit[k] > kOcWinPad ? hit[k] + kOcWinPad : end;
            wins.push_back({wl, wh});
        }
        readBytes += hi - lo, sinceYield += hi - lo;
        if (sinceYield >= (16u << 20)) {   // let the game's threads have the core now and then
            sinceYield = 0;
            Sleep(1);
        }
    };
    size_t si = 0, wi = 0;   // walk g_ocSeen and g_ocWin alongside the (upward) region walk
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        const uintptr_t base = (uintptr_t)mbi.BaseAddress;
        const uintptr_t end = base + mbi.RegionSize;
        if (!seen.empty() && seen.back().hi == base) seen.back().hi = end;
        else seen.push_back({base, end});
        info->regions++;
        size_t readBefore = readBytes;
        if (full) {
            readRange(base, end, base, end);
        } else {
            // split the region into pieces that were listed last time (covered) and pieces that were not (new).
            // Covered pieces: only the car windows, objects wholly inside the piece. New pieces: from kOcEdge
            // before to kOcEdge after, objects wholly inside that - exactly the objects that touch the new piece,
            // so no object is read twice or missed.
            while (si < g_ocSeen.size() && g_ocSeen[si].hi <= base) si++;
            while (wi < g_ocWin.size() && g_ocWin[wi].hi <= base) wi++;
            uintptr_t p = base;
            bool anyNew = false;
            for (size_t k = si; p < end; k++) {
                uintptr_t clo = k < g_ocSeen.size() ? g_ocSeen[k].lo : end;
                uintptr_t chi = k < g_ocSeen.size() ? g_ocSeen[k].hi : end;
                if (clo > end) clo = end;
                if (chi > end) chi = end;
                if (clo > p) {   // new piece [p, clo)
                    anyNew = true;
                    info->newKB += (clo - p) >> 10;
                    readRange(p > base + kOcEdge ? p - kOcEdge : base, clo + kOcEdge, base, end);
                    p = clo;
                }
                if (chi > p) {   // covered piece [p, chi): the windows in it
                    for (size_t w = wi; w < g_ocWin.size() && g_ocWin[w].lo < chi; w++) {
                        uintptr_t lo = g_ocWin[w].lo > p ? g_ocWin[w].lo : p;
                        uintptr_t hi = g_ocWin[w].hi < chi ? g_ocWin[w].hi : chi;
                        if (hi > lo) readRange(lo, hi, base, end);
                    }
                    p = chi;
                }
                if (k >= g_ocSeen.size()) break;
            }
            if (anyNew) info->newRegions++;
        }
        if (readBytes != readBefore) info->read++;
    }
    OcMerge(wins);
    g_ocSeen.swap(seen);   // VirtualQuery walks upward, so it comes out sorted and merged
    g_ocWin.swap(wins);
    info->windows = g_ocWin.size();
    info->readKB = readBytes >> 10;
    return n;
}

// A listed car (matrix address) still a car within 400 m of the eye?
static bool OcStillCar(uintptr_t m, uintptr_t v0, uintptr_t v1, const double* eye)
{
    __try {
        const uintptr_t* q = reinterpret_cast<const uintptr_t*>(m - 48);
        if (q[0] != v0 || q[2] != v1) return false;
        const float* X = reinterpret_cast<const float*>(m);
        return fabs(X[12] - eye[0]) < 400.0 && fabs(X[13] - eye[1]) < 400.0 && fabs(X[14] - eye[2]) < 400.0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Worker loop, while driving in VR: a pass every 2 s, and the list for the game thread.
// FH3 (11-05): with the quick passes the left eye flashed other parts of the picture, more often with more cars
// around. A car that drops out of the list for a pass loses its motion history (the game thread matches cars by
// address), so a quick pass now keeps every car of the last list that is still a car within 400 m, and the
// summary counts what the passes lost / gained / kept.
static void OcTick(const double* eyeIn, ULONGLONG now, uintptr_t v0, uintptr_t v1)
{
    static ULONGLONG lastOc, lastFull;
    static double lastEye[3];
    static int lastN;
    if (!v0 || now - lastOc < 2000) return;
    double eye[3] = {eyeIn[0], eyeIn[1], eyeIn[2]};
    if (eye[0] == 0 && eye[1] == 0 && eye[2] == 0) return;
    // full pass: new drive (no pass for 10 s), eye jumped > 500 m, car count halved, or 30 s old
    double jump = fabs(eye[0] - lastEye[0]) + fabs(eye[1] - lastEye[1]) + fabs(eye[2] - lastEye[2]);
    const char* why = now - lastOc > 10000 ? "new drive" : jump > 500.0 ? "camera jumped" : nullptr;
    if (!why && now - lastFull >= g_ocFullMs) why = "timed";   // (was fixed at 30 s; spike 2026-11-15: other_cars_full)
    lastOc = now;
    static uintptr_t tmp[kOcList];
    OcPassInfo info;
    ULONGLONG t0 = GetTickCount64();
    int prevN = lastN;
    int n = ScanAllCars(eye, tmp, kOcList, why != nullptr, &info, v0, v1);
    if (!why && prevN >= 4 && n * 2 < prevN) {   // half the cars gone: maybe moved, look everywhere
        why = "car count halved";
        n = ScanAllCars(eye, tmp, kOcList, true, &info, v0, v1);
    }
    if (info.full) lastFull = now;
    // against the last list: lost / gained; a quick pass keeps the lost ones that are still cars here
    static uintptr_t listPrev[kOcList];
    static int listN;
    static ULONGLONG lostQ, gainQ, keptQ, lostF, gainF;
    std::sort(tmp, tmp + n);
    {
        int found = n;
        for (int i = 0; i < listN; i++) {
            if (std::binary_search(tmp, tmp + found, listPrev[i])) continue;
            if (info.full) {
                lostF++;
            } else if (n < kOcList && OcStillCar(listPrev[i], v0, v1, eye)) {
                tmp[n++] = listPrev[i];
                keptQ++;
            } else {
                lostQ++;
            }
        }
        for (int i = 0; i < found; i++)
            if (!std::binary_search(listPrev, listPrev + listN, tmp[i])) (info.full ? gainF : gainQ)++;
        std::sort(tmp, tmp + n);
        memcpy(listPrev, tmp, sizeof(uintptr_t) * n);
        listN = n;
    }
    lastN = n;
    for (int k = 0; k < 3; k++) lastEye[k] = eye[k];
    AcquireSRWLockExclusive(&g_ocLock);
    memcpy(g_ocList, tmp, sizeof(uintptr_t) * n);
    g_ocListN = n;
    ReleaseSRWLockExclusive(&g_ocLock);
    ULONGLONG ms = GetTickCount64() - t0;
    static int said;
    static ULONGLONG qSum, qMax, fSum, fMax, qKB, fMB, newKB;
    static int qN, fN;
    if (info.full) fSum += ms, fMax = ms > fMax ? ms : fMax, fN++, fMB += info.readKB >> 10;
    else qSum += ms, qMax = ms > qMax ? ms : qMax, qN++, qKB += info.readKB;
    newKB += info.newKB;
    if (info.full || said < 6) {   // every full pass (2 a minute), and the first quick ones
        if (!info.full) said++;
        Log("other cars: %d within 400 m | %s pass%s%s: read %d of %d regions (%zu KB; unlisted %zu KB in %zu), "
            "%zu car window(s), %llu ms",
            n, info.full ? "full" : "quick", why ? " - " : "", why ? why : "", info.read, info.regions,
            info.readKB, info.newKB, info.newRegions, info.windows, ms);
    }
    if (qN + fN >= 30) {
        Log("other cars: %d quick passes avg %llu ms max %llu ms (%llu KB avg) | %d full avg %llu ms max %llu ms "
            "(%llu MB avg) | %llu KB unlisted | %d cars now",
            qN, qN ? qSum / qN : 0, qMax, qN ? qKB / qN : 0, fN, fN ? fSum / fN : 0, fMax, fN ? fMB / fN : 0, newKB, n);
        Log("other cars: list changes - quick passes lost %llu, gained %llu, kept %llu not found (still cars) | "
            "full passes lost %llu, gained %llu", lostQ, gainQ, keptQ, lostF, gainF);
        qSum = qMax = fSum = fMax = qKB = fMB = newKB = 0, qN = fN = 0;
        lostQ = gainQ = keptQ = lostF = gainF = 0;
    }
}
