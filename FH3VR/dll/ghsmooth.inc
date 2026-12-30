// ghsmooth.inc - warns when NVIDIA Smooth Motion is on (2026-12-29). Shared by all four mods: keep the copies the same.
//
// Smooth Motion is the graphics driver's own frame generation (NvPresent64.dll). It presents extra pictures the game
// never drew, so the mod's left / right labels stop matching: most pairs are dropped and the headset keeps jumping to
// the flat screen (an FH6 player's log, 12-29: 25 fps from the game, about 50 presents, 14 pairs and 75 drops in 5 s).
//
// The file being loaded alone is not enough (the driver may load it for something else), and drops alone can have other
// causes. So: the file loaded in the game AND the pairs failing, in two 5 s reports in a row.
//
// The warning stays up (GrayHorizon 12-29) and nothing else takes its place: other messages are not shown, the welcome pages
// wait for a start without it and learning mode is stopped (ghmenu.inc MenuTick) - it would learn from a broken picture.
// Three good reports in a row take it down again, so a false alarm cannot stay for the whole session.

// The rule on its own, so it can be tested without the driver
struct GhSmoothRule {
    int bad = 0, good = 0;
    bool on = false;
    bool Step(bool loaded, unsigned long long pairs, unsigned long long drops)
    {
        bad = loaded && drops >= 20 && drops > pairs ? bad + 1 : 0;
        good = pairs >= 100 && drops < 20 ? good + 1 : 0;   // (a flat menu has neither pairs nor drops: no verdict)
        if (bad >= 2) on = true;
        else if (good >= 3) on = false;
        return on;
    }
};

#ifndef GH_SMOOTH_TEST
volatile bool g_smoothOn;   // the warning is up: XrToastV shows nothing else

// Called with each 5 s report, before its counters are cleared
static void GhSmoothMotionCheck(unsigned long long pairs, unsigned long long drops)
{
    static GhSmoothRule rule;
    bool on = rule.Step(GetModuleHandleW(L"NvPresent64.dll") != nullptr, pairs, drops);
    if (on == g_smoothOn) return;
    char text[700] = "";
    if (on) {
        Log("WARNING: NVIDIA Smooth Motion looks to be on (NvPresent64.dll is loaded, %llu pairs and %llu desync drops in 5 s). "
            "It does not work with this mod: turn it off for this game in the NVIDIA App (Graphics)", pairs, drops);
        GhFmt(text, sizeof(text), "NVIDIA Smooth Motion looks to be on.\nIt breaks the 3D picture in this mod.\nTurn it off in the NVIDIA App.");
    } else {
        Log("smooth motion warning: the pairs are fine again (%llu pairs, %llu drops in 5 s) - taken down", pairs, drops);
    }
    g_smoothOn = on;
    AcquireSRWLockExclusive(&g_toastLock);
    if (on) {
        strcpy_s(g_toastText, text);
        g_toastT = GetTickCount64(), g_toastMs = ~0ull;   // (no end)
        g_toastVer++;
    } else {
        g_toastMs = 0;
    }
    ReleaseSRWLockExclusive(&g_toastLock);
}
#endif
