// ---- afr_warp: the left eye's picture moved to the right eye's moment ----------------------------
// Included by xrhook.cpp inside its anonymous namespace, after Barrier().
//
// The eyes are drawn on alternating game frames, so the left picture of a pair is one game frame older than the
// right one it is shown with. In that frame the car moves on (40 cm at 200 km/h and 144 fps), and everything passing
// the car is in a different place in each eye: the eyes read that as depth, so roadside objects look nearer and
// smaller and the road beside the car seems to rise (tester report 2026-10-18, also seen in other AFR mods).
//
// The warp moves every pixel of the left picture to where it is one frame later, seen from the left eye's head pose
// on the next frame's base camera (the game's or the stabilized one, before the head pose - what the game would have
// drawn for that eye a frame later): through its depth to a point; the player's car (cockpit, bonnet) and other cars
// move by their bodies' own change, the rest is static world. (First version 2026-10-18: the eye carried rigidly
// with the car body - with the stable camera that put the body's shake into one eye: jumpy.) The new position
// is found per output pixel by fixed-point iteration over that flow (s = x - flow(s)); among the positions that land
// on x the nearest surface wins, and where none does (background the car body covered a frame ago) the farthest
// surface seen is used.
//
// At the left eye's frame: the finished picture and the scene depth are copied (WarpKeep), and the left swapchain image
// stays acquired. At the right eye's frame, with both frames' cameras and cars known: flow, warp, the result into that
// same image, and only then is it released (WarpApply / WarpRelease). One image per eye per frame: a second
// acquire / release of the left swapchain in a frame (first version) was shown by Pimax OpenXR a frame late - the left
// eye lagged its head pose, smearing on head turns. Needs the scene depth: the one that frame was upscaled with (DLSS / FSR), else TAA's or one
// snapshotted for the warp alone (2026-11-13: no upscaler needed); off with half_rate. Ini setting afr_warp (default on), hotkey afr_warp.
//
// Plain views (SteamVR, Meta Link: each eye picture redrawn into a second swapchain at the runtime's own view; 2026-11-07):
// the left eye's redraw waits for the right eye's frame (plainLate) and is made from the warped picture - in the warp's
// own list, or on its own when the pair is not warped (WarpPlainLate). Still one acquire per swapchain per frame.
//
// HALF RATE (2026-11-15): one headset frame per game frame, the eye just drawn next to the other eye's picture
// from the game frame before. That older picture is moved to this frame's moment the same way, for either eye: every
// eye frame is kept (its own slot, src / depth [eye]), and on the next frame it is warped into a newly acquired image
// of its own swapchain. The submitted pose of the older eye stays the one it was rendered for (the warp keeps the head
// pose and moves the base camera), so the compositor's reprojection is as before.
//
// LAYERS (half rate with DLSS / FSR and the tag layer; 2026-11-15): a name tag has no depth of its own, so it
// moved with whatever was behind it and flickered over a moving car; the flat HUD was dragged along with the scene. Now
// the kept picture is the world alone (DxWarpWorld: upscaled and sharpened, before tags and HUD), with that frame's tag
// layer beside it. The warp moves the world by its depth, lays the tags over it - a tag near a car's roof moves as that
// car does on the screen, any other world-space UI as the scene behind it - and then this frame's HUD layer, not
// moved, with the kept eye's own shift. If the kept frame had the HUD layer and this one has none, the pair is not warped.
//
// FRESH TAGS (GrayHorizon's idea, 2026-11-15: "can the tag layer not be refreshed every frame, independent of the other
// layers?"): the game redraws the tag layer every game frame - for the eye it renders. So the older eye takes THIS
// frame's tags out of the other eye's layer: each pixel's ray is turned from the older eye's (moved) camera into the
// new eye's, with the small sideways step between the eyes at the tag's distance (its car's, when the pixel is in a
// listed car's tag place; else the scene's behind it). No guess of how a tag moves is left - a wrong distance costs a
// few pixels of stereo depth, not a jump. Where the other eye does not see (the outer edge of each eye's picture), the
// kept layer is moved as before.

const char kWarpHlsl[] = R"(
cbuffer C : register(b0) {
    float4 A0; float4 A1; float4 A2;   // eye -> eye one frame later, static world (xyz rows, w = translation)
    float4 B0; float4 B1; float4 B2;   // eye -> car-local (the player's car in the main pass, the other car in its pass)
    float4 E0; float4 E1; float4 E2;   // that car's local -> eye one frame later
    float4 tanE;                       // the eye's frustum: tan left, right, up, down
    float4 rs;                         // render (depth) size w, h, 1/w, 1/h
    float4 os;                         // output (picture) size w, h, 1/w, 1/h
    float4 misc;                       // jitter ndc xy, near plane, mode (0 main pass, 1 another car)
};
cbuffer L : register(b1) {
    float4 tk;                         // x = layers on, y = HUD layer on, z = its shift for this eye (pixels), w = UI alpha mode
    float4 tn;                         // x = cars, y = this frame's tag layer (the other eye's) is there, z = unused
    float4 R0; float4 R1; float4 R2;   // the kept eye's moved camera -> the new eye's camera (xyz rows, w = translation)
    float4 tanN;                       // the new eye's frustum: tan left, right, up, down
    float4 carT[32];                   // xy = where the car's tag is in the kept picture (output pixels), zw = its move; nearest car first
    float4 carN[32];                   // the same tag place in the NEW eye's picture: xy = its point (output pixels), zw = half width, half height (0 = not in that picture)
    float4 carB[32];                   // the tag's place round that point: half width, up, down (output pixels; wider off-axis and close up); w = its distance along the view axis
    float4 cb;                         // the label boxes' bands in Cen: x = the new eye's now (written this frame), y = the new eye's two frames ago, z = the kept eye's (one frame ago); -1 = not there; w = O rows there
    float4 K0; float4 K1; float4 K2;   // the kept eye's camera AS DRAWN -> the new eye's camera now (rows)
    float4 O0; float4 O1; float4 O2;   // the kept eye's camera as drawn -> the new eye's camera two frames ago (rows)
};
Texture2D<float> Depth : register(t0);
Texture2D<float2> Flow : register(t1);
Texture2D<float4> Src : register(t2);
Texture2D<float4> Tag : register(t3);
Texture2D<float4> Hud : register(t4);
Texture2D<float4> TagN : register(t5);
Texture2D<float4> Cen : register(t6);   // the labels' middles: per 16x16 tag-layer texels, sums of (x, y, 1) over label texels, spread wide
#ifdef FLOWPASS
RWTexture2D<float2> OutFlow : register(u0);
#else
RWTexture2D<float4> Out : register(u0);
#endif
SamplerState Lin : register(s0);

#ifdef FLOWPASS
// Hood view (misc.w = -0.25, 2026-12-09): the road test of the DLSS / FSR motion vectors (RoadLike in dxhook) - a flat,
// level surface in the lowest ~13 cm of the car box is road just past the hood, not car (the hood's "car area"
// looked too large)
float3 PeW(int2 q, float d)
{
    float2 uv = (float2(q) + 0.5) * rs.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2) - misc.xy;
    float3 ray = float3((ndc.x * (tanE.x + tanE.y) + tanE.y - tanE.x) * 0.5,
                        (ndc.y * (tanE.z + tanE.w) + tanE.z - tanE.w) * 0.5, 1);
    return ray * (misc.z / d);
}
bool RoadLikeW(int2 q, float3 loc)
{
    if (loc.y > -0.05) return false;
    int2 last = int2(rs.xy) - 1;
    int2 qx = min(q + int2(1, 0), last), qy = min(q + int2(0, 1), last);
    float d0 = Depth.Load(int3(q, 0)), dx = Depth.Load(int3(qx, 0)), dy = Depth.Load(int3(qy, 0));
    if (!(d0 > 0 && dx > 0 && dy > 0)) return false;
    float3 p0 = PeW(q, d0);
    float3 tx = PeW(qx, dx) - p0, ty = PeW(qy, dy) - p0;
    if (dot(tx, tx) > 0.04 || dot(ty, ty) > 0.04) return false;   // across an edge
    float3 ax = tx.x * B0.xyz + tx.y * B1.xyz + tx.z * B2.xyz;     // into the box frame
    float3 ay = ty.x * B0.xyz + ty.y * B1.xyz + ty.z * B2.xyz;
    float3 n = cross(ax, ay);
    float l = length(n);
    return l > 1e-9 && abs(n.y) > 0.85 * l;
}
// the shadow apron: how far a point (box frame) lies outside the car box's footprint, in metres
float ApR(float3 loc) { return length(max(abs(loc.xz) - float2(1.25, 2.9), 0)); }
// flow per render pixel: where its surface is one frame later, minus where it is now, in output pixels
[numthreads(8, 8, 1)]
void FLOW(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (p.x >= int(rs.x) || p.y >= int(rs.y)) return;
    float d = Depth.Load(int3(p, 0));
    float2 uv = (float2(p) + 0.5) * rs.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2) - misc.xy;
    float2 uvU = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float3 ray = float3((ndc.x * (tanE.x + tanE.y) + tanE.y - tanE.x) * 0.5,
                        (ndc.y * (tanE.z + tanE.w) + tanE.z - tanE.w) * 0.5, 1);
    bool car = misc.w > 0.5;
    if (car && !(d > 0)) return;
    // Build 13 (2026-11-16): the player's vehicle is a box round its origin, sized for a car - in a large truck the
    // roof, the far pillars and the mirrors lay outside it, went with the static world and were torn apart in every
    // moved frame (captures 2026-11-16 17:21). The seat height tells a truck: the eye (B's translation, in the
    // vehicle's own frame, y up from the ground) sits at about 1.1 m in a car and 2.3 m and more in a truck. From
    // 1.3 m up the box grows: wider (mirrors), longer (the bed behind) and as high as the eye plus the roof.
    // (only with the eye in the vehicle: in the chase view (chase_view=3d) the camera sits metres behind and above it -
    // its height said nothing about a truck and grew the box over the road behind the car, 2026-11-24)
    float big = abs(B2.w) < 2.5 && abs(B0.w) < 1.5 ? saturate((B1.w - 1.3) / 1.0) : 0;
    // the shadow apron (chase view): -misc.w = its size; size + 10 = the car is airborne and the band reaches the ground far
    // below (2026-11-25: off in the air, the car's shadow on the ground trailed a frame in the moved eye and jumped)
    float apS = -misc.w, apLow = -0.6;
    if (apS > 9.5) { apS -= 10.0; apLow = -50.0; }
    float3 pp;
    bool own = false;   // the player's car (the hood): moves with it, never held as rendered below
    if (d > 0) {
        float3 pe = ray * (misc.z / d);
        float3 loc = pe.x * B0.xyz + pe.y * B1.xyz + pe.z * B2.xyz + float3(B0.w, B1.w, B2.w);
        if (car) {
            // another car: only the pixels inside its body are rewritten
            if (!(abs(loc.x) < 1.2 && loc.y > -0.3 && loc.y < 1.8 && abs(loc.z) < 2.8)) return;
            // never inside the player's own vehicle (A carries its eye -> vehicle-local matrix in this pass; 2026-11-23)
            float3 own = pe.x * A0.xyz + pe.y * A1.xyz + pe.z * A2.xyz + float3(A0.w, A1.w, A2.w);
            float bigO = abs(A2.w) < 2.5 && abs(A0.w) < 1.5 ? saturate((A1.w - 1.3) / 1.0) : 0;
            if (abs(own.x) < 1.25 + 0.6 * bigO && own.y > -0.15 && own.y < max(1.9, A1.w + 1.2 * bigO) && abs(own.z) < 2.9 + 6.0 * bigO) return;
            pp = loc.x * E0.xyz + loc.y * E1.xyz + loc.z * E2.xyz + float3(E0.w, E1.w, E2.w);
        } else if (abs(loc.x) < 1.25 + 0.6 * big && loc.y > -0.15 && loc.y < max(1.9, B1.w + 1.2 * big) && abs(loc.z) < 2.9 + 6.0 * big &&
                   !(abs(misc.w + 0.25) < 0.05 && RoadLikeW(p, loc))) {
            pp = loc.x * E0.xyz + loc.y * E1.xyz + loc.z * E2.xyz + float3(E0.w, E1.w, E2.w);   // the player's car
            own = true;
        } else if (misc.w < -0.5 && abs(loc.x) < 2.0 * apS + 0.6 && abs(loc.z) < 4.1 * apS + 0.8 &&
                   loc.y > apLow - 0.05 * ApR(loc) && loc.y <= -0.15 + 0.05 * ApR(loc)) {
            // (2026-12-09: shadows round the car doubled in the chase view: the road plane is fitted under
            // the car - metres out a crowned or dipping road, a bump or the car's roll lifted the road above the box
            // floor (-0.15, 3 cm over the plane) and it went with the static world, the car's shadow on it too. The
            // band now widens 5 cm per metre away from the car's footprint.)
            // chase view (misc.w -1, the road plane known): the road just round the car, under the box floor, moves with
            // the car - its shadow lies there, and as static world it stayed a frame behind the car in the moved
            // (left) eye: a bare patch behind the car (2026-11-24). The road texture there slides a frame instead.
            // Its edge fades from the car's move to the world's (0.6 m across, 0.8 m along): a hard edge left a faint
            // outline where the two moves met (same day).
            float3 pc = loc.x * E0.xyz + loc.y * E1.xyz + loc.z * E2.xyz + float3(E0.w, E1.w, E2.w);
            float3 pw = pe.x * A0.xyz + pe.y * A1.xyz + pe.z * A2.xyz + float3(A0.w, A1.w, A2.w);
            // (its size: chase_apron_scale, -misc.w - a low sun throws the car's shadow past 2 m beside it, FH4 - default size 2 since 2026-12-11)
            float wa = saturate((2.0 * apS + 0.6 - abs(loc.x)) / 0.6) * saturate((4.1 * apS + 0.8 - abs(loc.z)) / 0.8);
            pp = lerp(pw, pc, wa * wa * (3 - 2 * wa));
        } else {
            pp = pe.x * A0.xyz + pe.y * A1.xyz + pe.z * A2.xyz + float3(A0.w, A1.w, A2.w);   // static world
        }
    }
    else pp = ray.x * A0.xyz + ray.y * A1.xyz + ray.z * A2.xyz;          // sky: the turn only
    float2 f = 0;
    if (pp.z > 1e-4) {
        float2 xy = pp.xy / pp.z;
        float2 ndcP = float2((2 * xy.x - (tanE.y - tanE.x)) / (tanE.x + tanE.y),
                             (2 * xy.y - (tanE.z - tanE.w)) / (tanE.z + tanE.w));
        float2 uvP = float2(ndcP.x * 0.5 + 0.5, 0.5 - ndcP.y * 0.5);
        f = clamp((uvP - uvU) * os.xy, -0.25 * os.xy, 0.25 * os.xy);
    }
    // Bumper view (misc.w = -0.4, 2026-12-09: a warp at the bottom of the bumper camera's picture): the road there
    // is half a metre from the camera and crosses far between the eyes' frames - stretched by the warp. Surfaces nearer
    // than 2.5 m stay as rendered (no move), fading in to the full move from 2.5 to 3.5 m.
    if (abs(misc.w + 0.4) < 0.05 && d > 0) f *= saturate((misc.z / d - 2.5) / 1.0);
    // Hood view (misc.w = -0.25, 2026-12-09: the road just past the hood stretched as on the bumper): the world
    // nearer than 4 m stays as rendered, the full move from 6 m (the camera sits higher and further back: the nearest road
    // it sees is a few metres out). The hood itself (own) moves with the car as before.
    if (abs(misc.w + 0.25) < 0.05 && d > 0 && !own) f *= saturate((misc.z / d - 4.0) / 2.0);
    OutFlow[p] = f;
}
#else
// as dxhook's UiAlpha / CR: the UI layers' opacity, and Catmull-Rom from 5 bilinear taps for the game-size tag layer
float UiA(float4 u) { return tk.w > 1.5 ? sqrt(saturate(u.a)) : (tk.w > 0.5 ? saturate(u.a) : 0.0); }
float4 TagCR(Texture2D<float4> Tg, float2 uv)
{
    float tw, th;
    Tg.GetDimensions(tw, th);
    float2 ts = float2(tw, th), its = 1.0 / ts;
    float2 pos = uv * ts;
    float2 c = floor(pos - 0.5) + 0.5;
    float2 f = pos - c;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 o12 = w2 / w12;
    float2 t0 = (c - 1.0) * its, t3 = (c + 2.0) * its, t12 = (c + o12) * its;
    float4 r = Tg.SampleLevel(Lin, float2(t12.x, t0.y), 0) * (w12.x * w0.y)
             + Tg.SampleLevel(Lin, float2(t0.x, t12.y), 0) * (w0.x * w12.y)
             + Tg.SampleLevel(Lin, t12, 0) * (w12.x * w12.y)
             + Tg.SampleLevel(Lin, float2(t3.x, t12.y), 0) * (w3.x * w12.y)
             + Tg.SampleLevel(Lin, float2(t12.x, t3.y), 0) * (w12.x * w3.y);
    float wsum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return saturate(r / wsum);
}
// where a far-away point seen at output pixel x was in the kept picture: the camera's turn only (output pixels)
float2 FarSrc(float2 x)
{
    float2 uv = x * os.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
    float3 pt = float3((ndc.x * (tanE.x + tanE.y) + tanE.y - tanE.x) * 0.5, (ndc.y * (tanE.z + tanE.w) + tanE.z - tanE.w) * 0.5, 1);
    float3 r = float3(dot(pt, A0.xyz), dot(pt, A1.xyz), dot(pt, A2.xyz));   // the turn undone (the rows of A are orthonormal)
    if (r.z < 1e-4) return x;
    float2 xy = r.xy / r.z;
    float2 n2 = float2((2 * xy.x - (tanE.y - tanE.x)) / (tanE.x + tanE.y), (2 * xy.y - (tanE.z - tanE.w)) / (tanE.z + tanE.w));
    return float2(n2.x * 0.5 + 0.5, 0.5 - n2.y * 0.5) * os.xy;
}
// output pixel x of the kept eye's moved picture, something z metres along its view axis there (0 = far away):
// where the new eye's picture has it (uv); false = outside that picture
bool ToNew(float2 x, float z, out float2 uvN, out float zN)
{
    zN = 1.0;
    float2 uv = x * os.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);
    float3 ray = float3((ndc.x * (tanE.x + tanE.y) + tanE.y - tanE.x) * 0.5, (ndc.y * (tanE.z + tanE.w) + tanE.z - tanE.w) * 0.5, 1);
    float3 q = ray.x * R0.xyz + ray.y * R1.xyz + ray.z * R2.xyz;
    if (z > 0.0) q = q * z + float3(R0.w, R1.w, R2.w);
    uvN = 0;
    if (q.z < 1e-4) return false;
    zN = q.z;                                   // how far along the new eye's view axis (in units of z; of the ray when z = 0)
    float2 xy = q.xy / q.z;
    float2 n2 = float2((2 * xy.x - (tanN.y - tanN.x)) / (tanN.x + tanN.y), (2 * xy.y - (tanN.z - tanN.w)) / (tanN.z + tanN.w));
    uvN = float2(n2.x * 0.5 + 0.5, 0.5 - n2.y * 0.5);
    return uvN.x > 0.0 && uvN.x < 1.0 && uvN.y > 0.0 && uvN.y < 1.0;
}
// The new eye's tag layer: is there label at this texel?
bool HasN(int2 q, int2 lastT)
{
    float4 t = TagN.Load(int3(clamp(q, 0, lastT), 0));
    return t.a > 0.0 || t.r + t.g + t.b > 0.0;
}
// A NAME TAG of the new eye's layer at or right beside uv0: the middle of its plate (uv). A name tag is drawn on a
// solid plate, a rectangle; from anywhere inside it, straight walks to its edges give the same rectangle, so every
// pixel of the tag finds the same middle. Anything that is not such a solid piece (a marker's loose letters, its
// pole) is refused - build 14 took those too and shredded them (capture 2026-11-15 19:52).
int RunX(int2 at, int dir, int stepX, int2 lastT)
{
    int x = at.x;
    [loop] for (int a = 1; a <= 200; a++) {
        int xx = at.x + dir * a * stepX;
        if (xx < 0 || xx > lastT.x || !HasN(int2(xx, at.y), lastT)) break;
        x = xx;
    }
    return x;
}
int RunY(int2 at, int dir, int stepY, int2 lastT)
{
    int y = at.y;
    [loop] for (int a = 1; a <= 80; a++) {
        int yy = at.y + dir * a * stepY;
        if (yy < 0 || yy > lastT.y || !HasN(int2(at.x, yy), lastT)) break;
        y = yy;
    }
    return y;
}
bool LabelMid(float2 uv0, out float2 mid)
{
    mid = uv0;
    float tw, th;
    TagN.GetDimensions(tw, th);
    float2 ts = float2(tw, th);
    int2 lastT = int2(ts) - 1;
    float k = th * os.w;                          // tag-layer texels per output pixel
    int2 h = int2(uv0 * ts);
    bool hit = false;
    static const float2 off[7] = {float2(0, 0), float2(0, -12), float2(0, 12), float2(-25, 0), float2(25, 0), float2(-50, 0), float2(50, 0)};
    [loop] for (int i = 0; i < 7; i++) {
        if (hit) break;
        int2 q = h + int2(off[i] * k);
        if (q.y >= 0 && q.y <= lastT.y && q.x >= 0 && q.x <= lastT.x && HasN(q, lastT)) { h = q; hit = true; }
    }
    if (!hit) return false;
    int stepX = max(1, int(3.0 * k)), stepY = max(1, int(2.0 * k));
    // up / down through the hit, then left / right along the middle row, then up / down through the middle column
    int yt = RunY(h, -1, stepY, lastT), yb = RunY(h, 1, stepY, lastT);
    int2 m = int2(h.x, (yt + yb) / 2);
    int xl = RunX(m, -1, stepX, lastT), xr = RunX(m, 1, stepX, lastT);
    m.x = (xl + xr) / 2;
    yt = RunY(m, -1, stepY, lastT);
    yb = RunY(m, 1, stepY, lastT);
    m.y = (yt + yb) / 2;
    float wPx = float(xr - xl) / k, hPx = float(yb - yt) / k;       // in output pixels
    // a plate: wide, flat, and solid out to its corners
    if (wPx < 0.012 * os.y || hPx < 0.003 * os.y || hPx > 0.05 * os.y || wPx < 2.0 * hPx) return false;
    int ix = (xr - xl) * 2 / 5, iy = (yb - yt) / 4;
    if (!HasN(m + int2(-ix, -iy), lastT) || !HasN(m + int2(ix, -iy), lastT) || !HasN(m + int2(-ix, iy), lastT) || !HasN(m + int2(ix, iy), lastT))
        return false;
    mid = (float2(m) + 0.5) / ts;
    return true;
}
// A point of the new eye's picture (uv), far away: where it is in this (moved) picture (output pixels), and how much
// larger a label there is drawn in the new eye's picture than in this one (the ratio of the distances along the axes).
bool FromNewM(float2 uvN, float3 m0, float3 m1, float3 m2, out float2 xK, out float sc)
{
    xK = 0;
    sc = 1.0;
    float2 ndc = float2(uvN.x * 2 - 1, 1 - uvN.y * 2);
    float3 rN = float3((ndc.x * (tanN.x + tanN.y) + tanN.y - tanN.x) * 0.5, (ndc.y * (tanN.z + tanN.w) + tanN.z - tanN.w) * 0.5, 1);
    float3 rK = float3(dot(rN, m0), dot(rN, m1), dot(rN, m2));   // the turn undone (the rows are orthonormal)
    if (rK.z < 1e-3) return false;
    sc = clamp(rK.z, 0.5, 2.0);
    float2 xy = rK.xy / rK.z;
    float2 n2 = float2((2 * xy.x - (tanE.y - tanE.x)) / (tanE.x + tanE.y), (2 * xy.y - (tanE.z - tanE.w)) / (tanE.z + tanE.w));
    xK = float2(n2.x * 0.5 + 0.5, 0.5 - n2.y * 0.5) * os.xy;
    return true;
}
bool FromNew(float2 uvN, out float2 xK, out float sc) { return FromNewM(uvN, R0.xyz, R1.xyz, R2.xyz, xK, sc); }
bool NearCar(float2 s, int c)
{
    float2 d = s - carT[c].xy;
    return abs(d.x) < carB[c].x && d.y > -carB[c].y && d.y < carB[c].z;
}

// the picture one frame later: for output pixel x, the source position s with s + flow(s) = x
[numthreads(8, 8, 1)]
void WARP(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (p.x >= int(os.x) || p.y >= int(os.y)) return;
    float2 x = float2(p) + 0.5;                 // output pixels
    float2 toR = rs.xy * os.zw;                 // output pixels -> render pixels
    float thr = 2.0 * max(1.0, os.x * rs.z);    // a render pixel's worth, and some
    int2 last = int2(rs.xy) - 1;
    float2 s = x, best = x, back = x;
    float bestD = -1.0, backD = 3.0e38;
    bool found = false;
    [unroll] for (int i = 0; i < 6; i++) {
        int2 q = clamp(int2(s * toR), 0, last);
        float2 f = Flow.Load(int3(q, 0));
        float d = Depth.Load(int3(q, 0));       // reverse Z: larger = nearer
        if (length(s + f - x) < thr && d > bestD) { best = s; bestD = d; found = true; }
        if (d < backD) { back = s; backD = d; }
        s = clamp(x - f, 0.5, os.xy - 0.5);
    }
    float2 sp = found ? best : back;
    // Catmull-Rom, not bilinear (2026-11-16): every moved frame reads the kept picture between its pixels, and bilinear
    // softened the cockpit on each head turn (next to DLSS-FG: "more blurry, but very consistent")
    float4 o = TagCR(Src, sp * os.zw);
    if (tk.x > 0.5) {
        // the name tags: one near a car's roof moves as that car does, anything else as the scene behind it
        int n = int(tn.x);
        // The cars come nearest first, each with the small place its own tag is drawn at (measured: about 2.1 m over
        // the car's origin). The first car whose place covers this pixel AND has tag there takes it: a tag drawn over
        // another car further off stays with its own, nearer car (2026-11-15: such tags flickered).
        float4 u = 0;
        bool got = false;
        if (tn.y > 0.5) {
            // FRESH TAGS: this frame's layer of the other eye, seen from this one (see the top of the file).
            // Each pixel is turned from this eye's (moved) camera into the new eye's - that gives a label's place. But a
            // label is a flat card the game draws upright on each eye's own picture and sizes by distance, so between
            // the eyes (22 degrees apart) its place turns while the card itself only shifts and changes size (by the
            // ratio of the distances along the two view axes). So:
            //  - a name tag (a solid plate, LabelMid) is taken over whole: shifted and scaled about its own middle;
            //  - anything else (markers) pixel by pixel: the right place, a little off in width and tilt.
            // No car is asked. Until build 16 a listed car's tag place claimed the labels in it - but the captures of
            // 2026-11-15 20:00 showed the tags on screen belong to players far beyond the car list, traffic carries
            // none, and a car driving past took the far tags behind it over with its own shift: off by ~40 pixels.
            // Build 18: the middle is no longer found per label (the plate walk of build 17 took name tags well - the
            // captures of 20:09 show them within a few pixels - but left markers, cut-off plates and a tag's small icons
            // to the pixel-by-pixel turn). Now a field of middles (Cen, made by the CEN passes below from the whole
            // layer): at every place, the middle of the label texels around it, weighted by nearness. All of one label -
            // and of a tight group of labels - see nearly the same middle, so the group goes over whole, shifted and
            // scaled about it. Far from that middle (a marker's pole reaching down to its place on the ground, which
            // is a real line in the world) the pixel-by-pixel turn takes over again: that is exact for the line.
            float dS = found ? bestD : backD;                 // the scene behind: its distance (10 m at least), or far away
            float2 uvS;
            float zS;
            if (ToNew(x, dS > 0.0 && dS < 1.0e30 ? max(misc.z / dS, 10.0) : 0.0, uvS, zS)) {
                float2 mid, cM;
                float scM;
                bool whole = false;
                bool own = false;
                // Build 20: each label's own box. Builds 18 / 19 took the middle from a wide blur of all label texels:
                // a name tag and a marker 500 pixels apart shared one middle (capture 2026-11-15 23:09) - the tag sat
                // 20 pixels off, and the marker's text, far from that middle, bent into the pixel-by-pixel turn.
                // Now Cen holds, per 16x16 texels, the box around the whole label that cell belongs to (CEN passes
                // below); its middle is the same for every pixel of the label, and no other label has a say.
                float tw, th;
                TagN.GetDimensions(tw, th);
                float2 ts = float2(tw, th);
                float cnw, cnh;
                Cen.GetDimensions(cnw, cnh);
                int2 cLast = int2(int(cnw) - 1, int(cnh) / 8 - 1);
                int bandH = int(cnh) / 8;
                float4 bx = tn.w > 0.5 ? Cen.Load(int3(clamp(int2(uvS * ts / 16.0), 0, cLast) + int2(0, int(cb.x) * bandH), 0)) : float4(1, 1, 0, 0);
                // Build 22: THIS eye's own label, moved. The captures of 2026-11-15 23:15 showed the game draws a
                // marker 4 to 6% narrower and 0.75 degrees more tilted in the left eye than in the right (the same
                // in the right eye one frame later, so no animation) - by a rule of its own layout that neither the
                // whole carry nor the pixel-by-pixel turn reproduces. So the other eye's layer is no longer the
                // picture of the label, only the measure of its move: the label's box there now against its box
                // there two frames ago gives the move per frame, and this eye's own kept layer (one frame old, its
                // own size, tilt and cover by the cockpit) is shown moved by that. Where a label is new in either
                // layer, the whole carry below stands in.
                // Build 23: the move is measured between the label's CENTRES OF MASS (bands 4..7, the same for every
                // cell of a box), not its box middles - a box edge jumps by a cell when a letter's cell is filled
                // a little more or less, and parts of one label then moved differently: torn icons and letters
                // (capture 2026-11-15 23:35). And whether this eye's kept layer has the label is asked once for
                // the label (round where its centre was), not per pixel.
                if (bx.z >= bx.x && cb.y >= 0.0 && cb.z >= 0.0) {
                    int2 cellN = clamp(int2(uvS * ts / 16.0), 0, cLast);
                    float4 gN = Cen.Load(int3(cellN + int2(0, (int(cb.x) + 4) * bandH), 0));
                    int2 cellO = clamp(int2(gN.xy / 16.0), 0, cLast);
                    // Build 11 (2026-11-16): where the label was two frames ago in the new eye's picture is asked where
                    // the camera's turn since then puts it (now -> the kept camera as drawn -> the new eye's camera two
                    // frames ago), not at its place now: on a quick turn of the head (or of the car) a label moves by
                    // more than half its own size in two frames, its box of two frames ago was no longer under its
                    // centre, the measure fell out for that frame and the stand-in below took the label - it changed
                    // place between the two ways from frame to frame (reported: the big labels flicker while the head moves
                    // fast). The place now is still asked if nothing is there.
                    if (cb.w > 0.5) {
                        float2 nN = float2(gN.x / ts.x * 2 - 1, 1 - gN.y / ts.y * 2);
                        float3 rN = float3((nN.x * (tanN.x + tanN.y) + tanN.y - tanN.x) * 0.5, (nN.y * (tanN.z + tanN.w) + tanN.z - tanN.w) * 0.5, 1);
                        float3 rK = float3(dot(rN, K0.xyz), dot(rN, K1.xyz), dot(rN, K2.xyz));
                        float3 rO = rK.x * O0.xyz + rK.y * O1.xyz + rK.z * O2.xyz;
                        if (rO.z > 1e-3) {
                            float2 xyO = rO.xy / rO.z;
                            float2 nO = float2((2 * xyO.x - (tanN.y - tanN.x)) / (tanN.x + tanN.y), (2 * xyO.y - (tanN.z - tanN.w)) / (tanN.z + tanN.w));
                            int2 cellP = int2(floor(float2(nO.x * 0.5 + 0.5, 0.5 - nO.y * 0.5) * ts / 16.0));
                            if (cellP.x >= 0 && cellP.y >= 0 && cellP.x <= cLast.x && cellP.y <= cLast.y) {
                                float4 bP = Cen.Load(int3(cellP + int2(0, int(cb.y) * bandH), 0));
                                if (bP.z >= bP.x) cellO = cellP;
                            }
                        }
                    }
                    float4 bO = Cen.Load(int3(cellO + int2(0, int(cb.y) * bandH), 0));
                    float4 gO = Cen.Load(int3(cellO + int2(0, (int(cb.y) + 4) * bandH), 0));
                    // Build 12 (2026-11-16): the label's weight now and two frames ago must agree within 12% (7% at first:
                    // a big marker fixed in the world now and then fell to the stand-in and moved a little). A wiper
                    // sweeping over the label in the new eye's picture cuts a strip off one side of it for a frame; its
                    // centre of mass then sits half that strip to the side, and the label of this eye was shown that far
                    // off for one frame (reported: a tag jumps sideways for a split second as the wiper passes; only up
                    // to 20% of the blocks could differ before, a jump of up to a tenth of the label's width). The
                    // stand-in below takes such a label - it needs no measure from the other eye.
                    if (gN.z > 0.5 && bO.z >= bO.x && gO.z > 0.5 && gN.z < 1.2 * gO.z && gO.z < 1.2 * gN.z
                        && gN.w < 1.12 * gO.w && gO.w < 1.12 * gN.w) {
                        // Build 25: the move is taken over into THIS eye's picture. The two pictures are turned 22
                        // degrees against each other, so the same turn of the head moves a label by different
                        // amounts in them (a label 26 degrees off this eye's axis and 4 off the other's: 1.23 times
                        // as far here - capture 2026-11-15 23:49, where the moved label fell 7 pixels short per frame
                        // and showed beside the real one while the head turned). Both centres go through the turn
                        // between the eyes; their difference there is the move here.
                        // Build 26: the moved picture keeps the head pose the kept eye was drawn with (the compositor
                        // turns it for the head, top of the file) - builds 22-25 moved the label by its whole move in
                        // the new eye, head turn included, so on a head turn the label got the turn twice and ran ahead
                        // of the scene (capture 2026-11-15 23:56: 28 pixels ahead of the buildings round it; "a green
                        // and white copy" until the head stops). Now: where the label was a frame ago in the kept
                        // picture = the middle of its places now and two frames ago, each turned from the new eye's
                        // camera AT THAT TIME into the kept eye's camera as drawn (pK); where it is now in the moved
                        // picture (cK); the move is the difference. Both ends come from the new eye's label through the
                        // same turn, so the eyes' differences in layout cancel.
                        float2 cK, pKt, pKo;
                        float scK, sc1, sc2;
                        bool okK = cb.w > 0.5 && FromNew(gN.xy / ts, cK, scK) && FromNewM(gN.xy / ts, K0.xyz, K1.xyz, K2.xyz, pKt, sc1)
                                   && FromNewM(gO.xy / ts, O0.xyz, O1.xyz, O2.xyz, pKo, sc2);
                        // (Build 7 tried dropping a measured move under 1-4 pixels for markers fixed in the world: they
                        // shook MORE - the car driving and bobbing moves a marker by parallax, which only the measure has;
                        // capture 2026-11-16 12:22: 8 pixels off. The measured move stays in full.)
                        float2 vPx = cK - 0.5 * (pKt + pKo);
                        if (okK && length(vPx) < 0.06 * os.y) {
                            // the label in this eye's kept layer: round where its centre was a frame ago
                            int2 cellK = int2((cK - vPx) * os.zw * ts / 16.0);
                            bool hasK = false;
                            float massK = 0.0;
                            [loop] for (int kj = -2; kj <= 2; kj++) {
                                [loop] for (int ki = -3; ki <= 3; ki++) {
                                    int2 q = cellK + int2(ki, kj);
                                    if (!hasK && q.x >= 0 && q.y >= 0 && q.x <= cLast.x && q.y <= cLast.y) {
                                        float4 bK = Cen.Load(int3(q + int2(0, int(cb.z) * bandH), 0));
                                        if (bK.z >= bK.x) {
                                            hasK = true;
                                            massK = Cen.Load(int3(q + int2(0, (int(cb.z) + 4) * bandH), 0)).w;
                                        }
                                    }
                                }
                            }
                            // Build 10: the label cut in the NEW eye's picture (behind its pillar or mirror): the middle
                            // of what is left of it moves at half the label's speed (one side stands still at the
                            // pillar), so the measure is no good - seen by its weight against this eye's own label.
                            // The stand-in below takes it.
                            if (gN.w < 0.8 * massK * scK * scK) hasK = false;
                            float2 uvK = (x - vPx) * os.zw;
                            if (hasK && uvK.x > 0.0 && uvK.x < 1.0 && uvK.y > 0.0 && uvK.y < 1.0) {
                                u = TagCR(Tag, uvK);
                                whole = true;
                                own = true;
                            }
                        }
                    }
                }
                // Build 10 (2026-11-16): THIS eye's own label with no good measure from the other eye - there it is
                // behind the pillar or the mirror, whole or in part (the game hides labels behind the cockpit in each
                // eye's own picture). Until now the moved frame then showed the other eye's label (cut, or nothing):
                // the label flickered every other frame. Now this eye's kept label stays, moved as the scene
                // at its middle (or by the camera's turn alone if the cockpit is there).
                if (!own && cb.z >= 0.0) {
                    int2 cellX = clamp(int2(x * os.zw * ts / 16.0), 0, cLast);
                    float4 bF = Cen.Load(int3(cellX + int2(0, int(cb.z) * bandH), 0));
                    float4 gF = Cen.Load(int3(cellX + int2(0, (int(cb.z) + 4) * bandH), 0));
                    if (bF.z >= bF.x && gF.z > 0.5) {
                        float2 gPx = gF.xy / ts * os.xy;
                        int2 qf = clamp(int2(gPx * toR), 0, last);
                        float dC = Depth.Load(int3(qf, 0));
                        float2 vF = (dC > 0.0 && misc.z < 2.5 * dC) ? gPx - FarSrc(gPx) : Flow.Load(int3(qf, 0));
                        float2 uvF = (x - vF) * os.zw;
                        if (uvF.x > 0.0 && uvF.x < 1.0 && uvF.y > 0.0 && uvF.y < 1.0) {
                            u = TagCR(Tag, uvF);
                            whole = true;
                            own = true;
                        }
                    }
                }
                if (!whole && bx.z >= bx.x) {
                    mid = 0.5 * (bx.xy + bx.zw) / ts;
                    if (FromNew(mid, cM, scM)) {
                        float2 uvM = mid + (x - cM) * scM * os.zw;
                        // outside the box (a marker's pole, a real line in the world): over to the pixel-by-pixel turn
                        float2 dOut = max(abs(uvS * ts - 0.5 * (bx.xy + bx.zw)) - 0.5 * (bx.zw - bx.xy), 0.0) * (os.y / th);
                        float far = smoothstep(0.0, 0.06 * os.y, length(dOut));
                        float2 uvB = lerp(uvM, uvS, far);
                        whole = true;
                        if (uvB.x > 0.0 && uvB.x < 1.0 && uvB.y > 0.0 && uvB.y < 1.0) {
                            u = TagCR(TagN, uvB);
                        }
                    }
                }
                if (!whole) {
                    u = TagCR(TagN, uvS);
                }
                // Build 26: the other eye's label behind THIS eye's cockpit. The game hides labels behind the cockpit
                // (mirror, wiper, pillars) in each eye's own picture; one taken from the other eye was drawn over them
                // (capture 2026-11-15 23:56: a marker behind the mirror shown on it). Labels are 8 m away and more, so
                // a surface nearer than 2.5 m covers them.
                // Build 10: this eye's own moved label too - its cover was drawn a frame ago and moved along with the
                // label, off the pillar's edge by the label's move; the cockpit of this picture clips it.
                if (dS > 0.0 && misc.z < 2.5 * dS) u = 0;
                got = true;
            }
        }
        // the kept layer, moved (no fresh layer, or this pixel is outside the other eye's picture)
        [loop] for (int c = 0; c < n; c++) {
            if (got) break;
            float2 s = x - carT[c].zw;
            if (NearCar(s, c)) {
                float4 t = TagCR(Tag, s * os.zw);
                if (t.a > 0.0 || t.r + t.g + t.b > 0.0) {
                    u = t;
                    got = true;
                }
            }
        }
        if (!got) {
            // a marker, or a tag with no listed car: it has no depth - moved as the scene behind it (a marker sits on its
            // building more often than not; as a far-away thing, FarSrc, markers over buildings flickered - build 5)
            float2 sf = sp;
            bool inCar = false;
            [loop] for (int c2 = 0; c2 < n; c2++)
                if (NearCar(sf, c2)) inCar = true;
            if (!inCar) {
                u = TagCR(Tag, sf * os.zw);
            }
        }
        // the tags with the tag layer's own alpha, as dxhook's HUD pass lays them on the new frames (FH3's hud_layer_alpha
        // is 0, additive: with UiA here the tags' see-through boxes were darkened in the new frames and not in the made
        // ones - at half rate the boxes flickered, 2026-12-16)
        o.rgb = saturate(o.rgb * (1.0 - saturate(u.a)) + max(u.rgb, 0.0));
        if (tk.y > 0.5) {   // this frame's flat HUD, where it belongs in this eye
            // (FH3 with an upscaler keeps its HUD layer at the game's size: scaled up here, as its own HUD blend does)
            float hdw, hdh;
            Hud.GetDimensions(hdw, hdh);
            float4 hu = (hdw == os.x && hdh == os.y) ? Hud.Load(int3(p.x - int(tk.z), p.y, 0))
                        : Hud.SampleLevel(Lin, (float2(p) + 0.5 - float2(tk.z, 0.0)) * os.zw, 0);
            o.rgb = saturate(o.rgb * (1.0 - UiA(hu)) + hu.rgb);
        }
        o.a = 1.0;
    }
    Out[p] = o;
}

// ---- the labels' boxes (small passes over the new eye's tag layer, 1/16 size) ----
// A cell holds a box (min x, min y, max x, max y, in tag-layer texels); min > max = no box.
static const float4 kNoBox = float4(1.0e9, 1.0e9, -1.0e9, -1.0e9);
// CEND: per 16x16 texels of the layer, the box around its label texels - if label fills the cell well. A thin
// line (a marker's pole, an underline) does not: it starts no box and joins none (it may take one over, CENV).
[numthreads(8, 8, 1)]
void CEND(uint3 id : SV_DispatchThreadID)
{
    float tw, th, cw, ch;
    TagN.GetDimensions(tw, th);
    Out.GetDimensions(cw, ch);
    ch = floor(ch / 8.0);                         // Out: eight bands, one above the other (cb)
    if (id.x >= uint(cw) || id.y >= uint(ch)) return;
    float4 b = kNoBox;
    float cnt = 0, mass = 0;
    float2 sum = 0;
    float2 its = 1.0 / float2(tw, th);
    [loop] for (int j = 0; j < 8; j++) {
        [loop] for (int i = 0; i < 8; i++) {
            float2 pos = float2(id.xy) * 16.0 + float2(i, j) * 2.0 + 1.0;      // the corner between four texels
            if (pos.x < tw && pos.y < th) {
                // Build 9 (2026-11-16): the centre of mass is weighed by how much label each texel holds, exactly per
                // texel. Until now every 2x2 block counted 1 or 0 at its middle: a label's edge moved the centre in
                // steps as it crossed blocks (a plate: +-1 pixel), and the labels shimmered while they moved.
                // Four taps on the block's edges give the pairs of texels left, right, above and below its middle.
                float4 tl = max(TagN.SampleLevel(Lin, (pos + float2(-0.5, 0.0)) * its, 0), 0.0);
                float4 tr = max(TagN.SampleLevel(Lin, (pos + float2(0.5, 0.0)) * its, 0), 0.0);
                float4 tu = max(TagN.SampleLevel(Lin, (pos + float2(0.0, -0.5)) * its, 0), 0.0);
                float4 td = max(TagN.SampleLevel(Lin, (pos + float2(0.0, 0.5)) * its, 0), 0.0);
                float wl = tl.a + tl.r + tl.g + tl.b, wr = tr.a + tr.r + tr.g + tr.b;
                float wu = tu.a + tu.r + tu.g + tu.b, wd = td.a + td.r + td.g + td.b;
                float wb = 2.0 * (wl + wr);                                    // the four texels' weights together
                sum += pos * wb + float2(wr - wl, wd - wu);
                mass += wb;
                float4 t = 0.5 * (tl + tr);
                if (t.a > 0.02 || t.r + t.g + t.b > 0.02) {
                    b.xy = min(b.xy, pos - 1.0);
                    b.zw = max(b.zw, pos + 1.0);
                    cnt += 1.0;
                }
            }
        }
    }
    // well filled: a fifth of the cell, and at least 8 texels across both ways (a pole or an underline is 4 to 6)
    Out[id.xy + uint2(0, uint(cb.x) * uint(ch))] = (cnt >= 6.0 && b.z - b.x >= 10.0) ? b : kNoBox;   // build 24: looser (thin letters, underlines); only a pole stays out
    Out[id.xy + uint2(0, (uint(cb.x) + 4) * uint(ch))] = float4(sum, cnt, mass);   // the cell's label: weighted sums of x, y; blocks; weight
}
// CENH: grow. A cell with a box takes in the boxes of the cells within 2 of it (so a gap of one cell - between
// letters, between a tag's plate and its icon - joins, a wider one keeps labels apart). Run 16 times: the box of the
// whole label reaches every cell of it (out to 32 cells = 512 texels away).
[numthreads(8, 8, 1)]
void CENH(uint3 id : SV_DispatchThreadID)
{
    float cw, ch, iw, ih;
    Out.GetDimensions(cw, ch);
    Tag.GetDimensions(iw, ih);
    // one of the two is the four-band texture (this frame's band of it), the other the single work texture
    int rOff = ih > ch ? int(cb.x) * int(ch) : 0;
    int wOff = ch > ih ? int(cb.x) * int(ih) : 0;
    ch = min(ch, ih);
    if (id.x >= uint(cw) || id.y >= uint(ch)) return;
    float4 b = Tag.Load(int3(int2(id.xy) + int2(0, rOff), 0));
    if (b.z >= b.x) {
        // build 24: 4 cells to the sides, 3 up and down. Build 23 joined within 2 and a marker's words fell into
        // separate boxes, differently from frame to frame while the head moved - each piece then measured its own,
        // wrong move (doubled and cut labels, captures 2026-11-15 23:42). Labels that merge share one move: harmless.
        [loop] for (int j = -3; j <= 3; j++) {
            [loop] for (int i = -4; i <= 4; i++) {
                int2 q = int2(id.xy) + int2(i, j);
                if (q.x >= 0 && q.y >= 0 && q.x < int(cw) && q.y < int(ch)) {
                    float4 n = Tag.Load(int3(q + int2(0, rOff), 0));
                    if (n.z >= n.x) { b.xy = min(b.xy, n.xy); b.zw = max(b.zw, n.zw); }
                }
            }
        }
    }
    Out[int2(id.xy) + int2(0, wOff)] = b;
}
// CENV: the last pass. A cell without a box takes the box of the nearest cell that has one - within 3 cells to the
// sides and below it, and up to 24 cells above it (a marker's pole hangs down from its label; with a box the pole
// moves with the label).
[numthreads(8, 8, 1)]
void CENV(uint3 id : SV_DispatchThreadID)
{
    float cw, ch, iw, ih;
    Out.GetDimensions(cw, ch);
    Tag.GetDimensions(iw, ih);
    int rOff = 0;                                 // reads the work texture, writes this frame's band (and band + 4)
    int wOff = int(cb.x) * int(ih);
    ch = ih;
    if (id.x >= uint(cw) || id.y >= uint(ch)) return;
    float4 b = Tag.Load(int3(int2(id.xy) + int2(0, rOff), 0));
    if (b.z < b.x) {
        float best = 1.0e9;
        [loop] for (int j = -24; j <= 3; j++) {
            [loop] for (int i = -6; i <= 6; i++) {
                int2 q = int2(id.xy) + int2(i, j);
                if (q.x >= 0 && q.y >= 0 && q.x < int(cw) && q.y < int(ch)) {
                    float4 n = Tag.Load(int3(q + int2(0, rOff), 0));
                    float d = float(4 * i * i + j * j);
                    if (n.z >= n.x && d < best) { best = d; b = n; }
                }
            }
        }
    }
    Out[int2(id.xy) + int2(0, wOff)] = b;
}
// CENC: the label's centre of mass - the sums of every cell in its box (band + 4, CEND). Four-band texture -> work.
[numthreads(8, 8, 1)]
void CENC(uint3 id : SV_DispatchThreadID)
{
    float cw, ch;
    Out.GetDimensions(cw, ch);
    if (id.x >= uint(cw) || id.y >= uint(ch)) return;
    int band = int(cb.x) * int(ch);
    float4 b = Tag.Load(int3(int2(id.xy) + int2(0, band), 0));
    float4 acc = 0;
    if (b.z >= b.x) {
        int2 c0 = clamp(int2(b.xy / 16.0), 0, int2(cw, ch) - 1), c1 = clamp(int2(b.zw / 16.0), 0, int2(cw, ch) - 1);
        c1 = min(c1, c0 + int2(95, 31));           // 1536 x 512 texels at most
        // Build 9: one more cell to each side. A label's side edge reaching into the next cell starts no box there
        // until it is 10 texels in (CEND: a pole must not) - that strip was left out of the sum, then came in all at
        // once: the centre jumped by pixels every 16 pixels the label moved. Other labels are 5 cells away at least
        // (nearer ones share the box, CENH). Not above or below: a strip there is in at once, and the pole hangs below.
        int x0 = max(c0.x - 1, 0), x1 = min(c1.x + 1, int(cw) - 1);
        [loop] for (int cy = c0.y; cy <= c1.y; cy++) {
            [loop] for (int cx = x0; cx <= x1; cx++)
                acc += Tag.Load(int3(cx, cy + band + 4 * int(ch), 0));
        }
    }
    Out[id.xy] = (acc.z > 0.5 && acc.w > 1.0e-3) ? float4(acc.xy / acc.w, acc.z, acc.w) : float4(0, 0, 0, 0);
}
// CENW: that centre into band + 4 (over the cells' sums, which are done with). Work -> four-band texture.
[numthreads(8, 8, 1)]
void CENW(uint3 id : SV_DispatchThreadID)
{
    float cw, ch;
    Tag.GetDimensions(cw, ch);
    if (id.x >= uint(cw) || id.y >= uint(ch)) return;
    Out[int2(id.xy) + int2(0, (int(cb.x) + 4) * int(ch))] = Tag.Load(int3(id.xy, 0));
}
#endif
)";

struct Warp {
    bool tried, ok;
    ID3D12RootSignature* rs;
    ID3D12PipelineState *psoFlow, *psoWarp;
    ID3D12PipelineState* psoCen[5];             // the field of label middles: sums, spread across, spread down
    ID3D12Resource *cenA, *cenB;                // 1/16 of the tag layer, RGBA32F; UNORDERED_ACCESS between uses
    UINT cw, ch;
    ID3D12Resource* cenTagFor;
    uint32_t cenSeq;                            // warp frames counted
    int cenGen[2];                              // per eye: which of its two bands holds its latest boxes
    float cenRot[2][2][9];                      // per eye and band: the eye's camera turn when it was written
    uint32_t cenAt[2][2];                       // per eye and band: the warp frame it was written in (0 = never)                  // the tag layer the CEND table was made for
    bool cenTried;
    ID3D12DescriptorHeap* heap;
    UINT inc;
    ID3D12Resource *src[2], *out, *depth[2], *flow;   // src / depth: COPY_DEST, out / flow: UNORDERED_ACCESS between uses
                                                // ([0] the left eye; [1] the right eye, half rate only)
    UINT rw, rh;
    ID3D12Resource* tag[2];                     // layers: the kept frame's tag layer (game size), COPY_DEST between uses
    UINT tw, th;
    DXGI_FORMAT tfmt;
    bool layered[2], kHud[2];                   // the kept picture is the world alone (+ tag[]) / its frame had the HUD layer
    ID3D12Resource* hudFor[2];                  // the HUD layer each slot's descriptor was made for
    ID3D12Resource* tagNFor[2];                 // the same for this frame's tag layer (fresh tags)
    LONG64 fresh;
    ID3D12Resource* cb;                         // the tags' constants, one 512-byte block per command allocator
    uint8_t* cbMap;
    LONG64 lay, skipHud;
    bool have[2];                               // src / depth [eye] hold that eye's last picture (full rate: [0], the pair being built)
    bool held;                                  // the left swapchain image heldIdx is still acquired (released by WarpRelease)
    uint32_t heldIdx;
    bool plainLate;                             // plain views: the left eye's plain redraw waits for the warp (see above)
    EyeRender eyeK[2];                          // the frame each kept picture was rendered for
    LONG64 applied, skipped, cars;
    LONG64 skipDepth, skipSize, skipPair, skipJump;   // why (skipped is their sum): see WarpReport
} g_warp;

bool WarpInit(UINT rw, UINT rh)
{
    Warp& w = g_warp;
    if (w.tried) return w.ok;
    w.tried = true;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{g_fmt};
    if (FAILED(g_dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
        !(fs.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW)) {
        Log("warp: the picture format %d cannot be written by a compute shader here - afr_warp off", (int)g_fmt);
        return false;
    }
    ID3DBlob *csF = nullptr, *csW = nullptr, *err = nullptr;
    D3D_SHADER_MACRO defF[] = {{"FLOWPASS", "1"}, {nullptr, nullptr}};
    ID3DBlob* csC[5] = {};
    if (FAILED(D3DCompile(kWarpHlsl, sizeof(kWarpHlsl) - 1, nullptr, defF, nullptr, "FLOW", "cs_5_0", 0, 0, &csF, &err)) ||
        FAILED(D3DCompile(kWarpHlsl, sizeof(kWarpHlsl) - 1, nullptr, nullptr, nullptr, "WARP", "cs_5_0", 0, 0, &csW, &err)) ||
        FAILED(D3DCompile(kWarpHlsl, sizeof(kWarpHlsl) - 1, nullptr, nullptr, nullptr, "CEND", "cs_5_0", 0, 0, &csC[0], &err)) ||
        FAILED(D3DCompile(kWarpHlsl, sizeof(kWarpHlsl) - 1, nullptr, nullptr, nullptr, "CENH", "cs_5_0", 0, 0, &csC[1], &err)) ||
        FAILED(D3DCompile(kWarpHlsl, sizeof(kWarpHlsl) - 1, nullptr, nullptr, nullptr, "CENV", "cs_5_0", 0, 0, &csC[2], &err)) ||
        FAILED(D3DCompile(kWarpHlsl, sizeof(kWarpHlsl) - 1, nullptr, nullptr, nullptr, "CENC", "cs_5_0", 0, 0, &csC[3], &err)) ||
        FAILED(D3DCompile(kWarpHlsl, sizeof(kWarpHlsl) - 1, nullptr, nullptr, nullptr, "CENW", "cs_5_0", 0, 0, &csC[4], &err))) {
        Log("warp: shader compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 7, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 7}};
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 52};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {2, ranges};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   // b1: the layers (tags, HUD)
    params[2].Descriptor = {1, 0};
    D3D12_STATIC_SAMPLER_DESC samp{};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    D3D12_ROOT_SIGNATURE_DESC rsd{3, params, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* rsb = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err);
    if (SUCCEEDED(hr)) hr = g_dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&w.rs));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = w.rs;
    cd.CS = {csF->GetBufferPointer(), csF->GetBufferSize()};
    if (SUCCEEDED(hr)) hr = g_dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&w.psoFlow));
    cd.CS = {csW->GetBufferPointer(), csW->GetBufferSize()};
    if (SUCCEEDED(hr)) hr = g_dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&w.psoWarp));
    for (int c = 0; c < 5 && SUCCEEDED(hr); c++) {
        cd.CS = {csC[c]->GetBufferPointer(), csC[c]->GetBufferSize()};
        hr = g_dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&w.psoCen[c]));
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 56, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (SUCCEEDED(hr)) hr = g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&w.heap));
    if (FAILED(hr)) {
        Log("warp: pipeline setup failed 0x%08x - afr_warp off", hr);
        return false;
    }
    w.inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.SampleDesc.Count = 1;
    auto make = [&](UINT tw, UINT th, DXGI_FORMAT f, bool uav, D3D12_RESOURCE_STATES st, ID3D12Resource** r) {
        td.Width = tw, td.Height = th, td.Format = f;
        td.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        return SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, st, nullptr, IID_PPV_ARGS(r)));
    };
    int nSlots = g_halfPace ? 2 : 1;   // half rate keeps both eyes (half_rate is read once, at the start)
    bool made = make(g_ow, g_oh, g_fmt, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &w.out) &&
                make(rw, rh, DXGI_FORMAT_R16G16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &w.flow);
    for (int e = 0; e < nSlots && made; e++)
        made = make(g_ow, g_oh, g_fmt, false, D3D12_RESOURCE_STATE_COPY_DEST, &w.src[e]) &&
               make(rw, rh, DXGI_FORMAT_R32_FLOAT, false, D3D12_RESOURCE_STATE_COPY_DEST, &w.depth[e]);
    if (made) {   // the layers' constants (zero = no layers)
        D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 2048 * kFrames;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* m = nullptr;
        made = SUCCEEDED(g_dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&w.cb))) &&
               SUCCEEDED(w.cb->Map(0, nullptr, &m));
        w.cbMap = static_cast<uint8_t*>(m);
        if (made) memset(w.cbMap, 0, 2048 * kFrames);
    }
    if (!made) {
        Log("warp: could not allocate its images (%ux%u, %ux%u; VRAM?) - afr_warp off", g_ow, g_oh, rw, rh);
        return false;
    }
    w.rw = rw, w.rh = rh;
    // per kept eye e, at 16 * e:  [0..7] warp pass: depth, flow, picture, kept tag layer, HUD layer, this frame's tag
    // layer, the field of label middles, output;  [8..15] flow pass: depth, -, -, -, -, -, -, flow.
    // (tags / HUD / middles: null until used - WarpTagTex, WarpApply, WarpCen)
    // at 32, 40, 48: the three passes that make the field of middles (WarpCen)
    auto at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = w.heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * w.inc; return h; };
    auto srv = [&](ID3D12Resource* r, DXGI_FORMAT f, UINT i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = f;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(r, &sv, at(i));
    };
    auto uav = [&](ID3D12Resource* r, DXGI_FORMAT f, UINT i) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = f;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_dev->CreateUnorderedAccessView(r, nullptr, &uv, at(i));
    };
    for (int e = 0; e < nSlots; e++) {
        UINT b = 16u * UINT(e);
        srv(w.depth[e], DXGI_FORMAT_R32_FLOAT, b + 0);
        srv(w.flow, DXGI_FORMAT_R16G16_FLOAT, b + 1);
        srv(w.src[e], g_fmt, b + 2);
        srv(nullptr, g_fmt, b + 3);
        srv(nullptr, g_fmt, b + 4);
        srv(nullptr, g_fmt, b + 5);
        srv(nullptr, DXGI_FORMAT_R32G32B32A32_FLOAT, b + 6);
        uav(w.out, g_fmt, b + 7);
        srv(w.depth[e], DXGI_FORMAT_R32_FLOAT, b + 8);
        srv(nullptr, DXGI_FORMAT_R16G16_FLOAT, b + 9);
        for (UINT z = 10; z <= 13; z++) srv(nullptr, g_fmt, b + z);
        srv(nullptr, DXGI_FORMAT_R32G32B32A32_FLOAT, b + 14);
        uav(w.flow, DXGI_FORMAT_R16G16_FLOAT, b + 15);
    }
    for (UINT t = 0; t < 3; t++) {   // the middles' three tables: everything null until WarpCen
        UINT b = 32 + 8 * t;
        srv(nullptr, DXGI_FORMAT_R32_FLOAT, b + 0);
        srv(nullptr, DXGI_FORMAT_R16G16_FLOAT, b + 1);
        for (UINT z = 2; z <= 5; z++) srv(nullptr, g_fmt, b + z);
        srv(nullptr, DXGI_FORMAT_R32G32B32A32_FLOAT, b + 6);
        uav(nullptr, DXGI_FORMAT_R32G32B32A32_FLOAT, b + 7);
    }
    if (g_dev->GetDeviceRemovedReason() != S_OK) return false;
    w.ok = true;
    if (g_halfPace)
        Log("warp: ready (half rate) - each eye's picture (%ux%u) is moved one game frame on while the other eye is drawn, "
            "flow at %ux%u", g_ow, g_oh, rw, rh);
    else
        Log("warp: ready - the left eye's picture (%ux%u) is moved to the right eye's moment, flow at %ux%u", g_ow, g_oh, rw, rh);
    return true;
}

// Layers: the kept eye's copy of the tag layer (made on first use, the size and format of dxhook's) and its descriptor.
bool WarpTagTex(int ke, ID3D12Resource* tagL)
{
    Warp& w = g_warp;
    D3D12_RESOURCE_DESC td = tagL->GetDesc();
    if (w.tag[ke]) return UINT(td.Width) == w.tw && td.Height == w.th && td.Format == w.tfmt;
    if (w.tag[0] && (UINT(td.Width) != w.tw || td.Height != w.th || td.Format != w.tfmt)) return false;
    td.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&w.tag[ke])))) {
        w.tag[ke] = nullptr;
        return false;
    }
    w.tw = UINT(td.Width), w.th = td.Height, w.tfmt = td.Format;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = td.Format;   // as dxhook views it
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE h = w.heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(16 * ke + 3) * w.inc;
    g_dev->CreateShaderResourceView(w.tag[ke], &sv, h);
    Log("warp layers: eye %d keeps its name tags apart (%ux%u)", ke, w.tw, w.th);
    return true;
}

// The field of label middles: its two small textures and descriptor tables, made on first use (and its first table
// again when dxhook's tag layer is another texture). False = not available (the labels are then turned pixel by pixel).
bool WarpCen(ID3D12Resource* tagN)
{
    Warp& w = g_warp;
    auto at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = w.heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * w.inc; return h; };
    D3D12_RESOURCE_DESC td = tagN->GetDesc();
    if (!w.cenA) {
        if (w.cenTried) return false;
        w.cenTried = true;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC cd{};
        cd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        cd.Width = (td.Width + 15) / 16;
        cd.Height = (td.Height + 15) / 16;
        cd.DepthOrArraySize = cd.MipLevels = 1;
        cd.SampleDesc.Count = 1;
        cd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        cd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        // A: four bands one above the other - per eye its boxes of the last two frames it was the new eye; B: work
        D3D12_RESOURCE_DESC cdA = cd;
        cdA.Height = cd.Height * 8;   // 0..3 the boxes, 4..7 the labels' centres of mass
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&w.cenB))) ||
            FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cdA, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&w.cenA)))) {
            w.cenA = w.cenB = nullptr;
            Log("warp layers: no memory for the field of label middles - labels are turned pixel by pixel");
            return false;
        }
        w.cw = UINT(cd.Width), w.ch = cd.Height;
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_dev->CreateUnorderedAccessView(w.cenA, nullptr, &uv, at(32 + 7));   // sums -> A
        g_dev->CreateShaderResourceView(w.cenA, &sv, at(40 + 3));             // across: A -> B
        g_dev->CreateUnorderedAccessView(w.cenB, nullptr, &uv, at(40 + 7));
        g_dev->CreateShaderResourceView(w.cenB, &sv, at(48 + 3));             // down: B -> A
        g_dev->CreateUnorderedAccessView(w.cenA, nullptr, &uv, at(48 + 7));
        g_dev->CreateShaderResourceView(w.cenA, &sv, at(6));                  // the warp pass, either eye
        g_dev->CreateShaderResourceView(w.cenA, &sv, at(16 + 6));
        Log("warp layers: field of label middles ready (%ux%u) - labels go over whole", w.cw, w.ch);
    }
    if ((td.Width + 15) / 16 != w.cw || (td.Height + 15) / 16 != w.ch) return false;
    if (tagN != w.cenTagFor) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = td.Format;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(tagN, &sv, at(32 + 5));
        g_dev->CreateShaderResourceView(tagN, &sv, at(48 + 5));   // the last pass weighs the labels
        w.cenTagFor = tagN;
    }
    return true;
}

// The game's render size changed while running (live render scale, 2026-12-04): the flow field and the kept depth follow
// it. Until then the warp skipped every pair ("depth size changed") until the size went back to the one at the start.
// Waits for every list sent so far (their descriptors name the old images), once per resize; called while g_list
// records this frame, which is not sent yet.
void WarpDropLayers();
bool WarpRenderResize(UINT rw, UINT rh)
{
    Warp& w = g_warp;
    if (!w.ok || !rw || !rh) return false;
    UINT64 last = g_fenceNext - 1;
    if (last && g_fence->GetCompletedValue() < last) {
        g_fence->SetEventOnCompletion(last, g_fenceEvt);
        WaitForSingleObject(g_fenceEvt, 1000);
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.SampleDesc.Count = 1;
    td.Width = rw, td.Height = rh;
    int nSlots = g_halfPace ? 2 : 1;
    ID3D12Resource *flow = nullptr, *depth[2] = {};
    td.Format = DXGI_FORMAT_R16G16_FLOAT, td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    bool made = SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                         IID_PPV_ARGS(&flow)));
    td.Format = DXGI_FORMAT_R32_FLOAT, td.Flags = D3D12_RESOURCE_FLAG_NONE;
    for (int e = 0; e < nSlots && made; e++)
        made = SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                        IID_PPV_ARGS(&depth[e])));
    if (!made) {
        if (flow) flow->Release();
        for (auto* d : depth) if (d) d->Release();
        Log("warp: could not make its %ux%u images for the new render size (VRAM?) - skipped until the size changes", rw, rh);
        return false;
    }
    auto at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = w.heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * w.inc; return h; };
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uv.Format = DXGI_FORMAT_R16G16_FLOAT;
    for (int e = 0; e < nSlots; e++) {   // the same slots as WarpInit
        UINT b = 16u * UINT(e);
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        g_dev->CreateShaderResourceView(depth[e], &sv, at(b + 0));
        g_dev->CreateShaderResourceView(depth[e], &sv, at(b + 8));
        sv.Format = DXGI_FORMAT_R16G16_FLOAT;
        g_dev->CreateShaderResourceView(flow, &sv, at(b + 1));
        g_dev->CreateUnorderedAccessView(flow, nullptr, &uv, at(b + 15));
    }
    if (w.flow) w.flow->Release();
    w.flow = flow;
    for (int e = 0; e < nSlots; e++) {
        if (w.depth[e]) w.depth[e]->Release();
        w.depth[e] = depth[e];
    }
    Log("warp: render size %ux%u -> %ux%u: flow and depth made again", w.rw, w.rh, rw, rh);
    w.rw = rw, w.rh = rh;
    w.have[0] = w.have[1] = false;
    WarpDropLayers();   // the tag layer is the game's size too
    return true;
}

// The kept tag-layer copies and the field of label middles are the game's tag layer's size: made again at their next use.
// (GPU idle: called right after the waits above / in XrHeadsetResize)
void WarpDropLayers()
{
    Warp& w = g_warp;
    for (auto*& t : w.tag)
        if (t) t->Release(), t = nullptr;
    if (w.cenA) w.cenA->Release(), w.cenA = nullptr;
    if (w.cenB) w.cenB->Release(), w.cenB = nullptr;
    w.cenTried = false;
    w.cenTagFor = nullptr;
    w.hudFor[0] = w.hudFor[1] = w.tagNFor[0] = w.tagNFor[1] = nullptr;
    w.layered[0] = w.layered[1] = false;
}

// The headset image size changed (XrHeadsetResize, every list sent so far finished): the moved picture and the kept
// pictures follow it.
bool WarpOutputResize()
{
    Warp& w = g_warp;
    if (!w.ok) return false;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.SampleDesc.Count = 1;
    td.Width = g_ow, td.Height = g_oh, td.Format = g_fmt;
    int nSlots = g_halfPace ? 2 : 1;
    ID3D12Resource *out = nullptr, *src[2] = {};
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    bool made = SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                         IID_PPV_ARGS(&out)));
    td.Flags = D3D12_RESOURCE_FLAG_NONE;
    for (int e = 0; e < nSlots && made; e++)
        made = SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                        IID_PPV_ARGS(&src[e])));
    if (!made) {
        if (out) out->Release();
        for (auto* r : src) if (r) r->Release();
        Log("warp: could not make its %ux%u pictures for the new headset image size (VRAM?) - warp off", g_ow, g_oh);
        w.ok = false;
        return false;
    }
    auto at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = w.heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * w.inc; return h; };
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = g_fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = g_fmt;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    for (int e = 0; e < nSlots; e++) {   // the same slots as WarpInit
        UINT b = 16u * UINT(e);
        g_dev->CreateShaderResourceView(src[e], &sv, at(b + 2));
        g_dev->CreateUnorderedAccessView(out, nullptr, &uv, at(b + 7));
    }
    if (w.out) w.out->Release();
    w.out = out;
    for (int e = 0; e < nSlots; e++) {
        if (w.src[e]) w.src[e]->Release();
        w.src[e] = src[e];
    }
    w.have[0] = w.have[1] = false;
    WarpDropLayers();
    Log("warp: headset image size now %ux%u - its pictures made again", g_ow, g_oh);
    return true;
}

// At the left eye's frame (half rate: at every eye frame, into that eye's slot); img: its finished picture, state
// RENDER_TARGET; in g_list: keep the picture and the depth. upRec: DxUpscaleRecord made img in this list (layers).
void WarpKeep(ID3D12Resource* img, const EyeRender& f, bool upRec = false)
{
    int ke = g_halfPace ? (f.eye == 1 ? 1 : 0) : 0;
    g_warp.have[ke] = false;
    g_warp.layered[ke] = g_warp.kHud[ke] = false;
    int dState = 0;
    ID3D12Resource* d = DxWarpDepth(&dState);
    if (!d || (f.camValid & 7) != 7) {
        g_warp.skipped++;
        g_warp.skipDepth++;
        return;
    }
    D3D12_RESOURCE_DESC dd = d->GetDesc();
    if (!WarpInit(UINT(dd.Width), dd.Height)) return;
    if ((UINT(dd.Width) != g_warp.rw || dd.Height != g_warp.rh) && !WarpRenderResize(UINT(dd.Width), dd.Height)) {
        g_warp.skipped++;
        g_warp.skipSize++;
        return;
    }
    ID3D12Resource* tagL = nullptr;
    bool hudIn = false;
    ID3D12Resource* world = g_halfPace && upRec ? DxWarpWorld(&tagL, &hudIn) : nullptr;
    if (world && tagL && WarpTagTex(ke, tagL)) {
        // layers: the world alone, and this frame's tags beside it
        g_list->CopyResource(g_warp.src[ke], world);
        Barrier(tagL, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g_list->CopyResource(g_warp.tag[ke], tagL);
        Barrier(tagL, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g_warp.layered[ke] = true;
        g_warp.kHud[ke] = hudIn;
    } else {
        Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g_list->CopyResource(g_warp.src[ke], img);
        Barrier(img, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    Barrier(d, D3D12_RESOURCE_STATES(dState), D3D12_RESOURCE_STATE_COPY_SOURCE);
    g_list->CopyResource(g_warp.depth[ke], d);
    Barrier(d, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATES(dState));
    g_warp.eyeK[ke] = f;
    g_warp.have[ke] = true;
}

// The 5 s report line (xrhook): what the warp did with the last 5 s of stereo pairs. Players (and GrayHorizon) cannot tell
// it on from off by eye, so this line is how a log answers "is the warp running?" (a player's FH5 report, 2026-10-20).
// pairs: stereo pairs in those 5 s (no line without any: menus, flat screen); off: why it cannot run at all, else null.
void WarpReport(unsigned long long pairs, const char* off)
{
    Warp& w = g_warp;
    static LONG64 la, ls, ld, lz, lp, lj, ll, lh, lf, lc;
    LONG64 oc = w.cars - lc;   // other-car flow passes (2026-11-23)
    lc = w.cars;
    LONG64 fr = w.fresh - lf;
    lf = w.fresh;
    LONG64 a = w.applied - la, s = w.skipped - ls, d = w.skipDepth - ld, z = w.skipSize - lz, p = w.skipPair - lp,
           j = w.skipJump - lj, ly = w.lay - ll, sh = w.skipHud - lh;
    la = w.applied, ls = w.skipped, ld = w.skipDepth, lz = w.skipSize, lp = w.skipPair, lj = w.skipJump;
    ll = w.lay, lh = w.skipHud;
    if (pairs && g_halfPace && !off)
        Log("warp layers (5s): %lld of %lld warped frames had tags and HUD kept apart, %lld with this frame's tags; %lld not warped "
            "(the HUD layer came or went)", ly, a, fr, sh);
    if (!pairs) return;
    if (off)
        Log("warp (5s): off - %s", off);
    else if (w.tried && !w.ok)
        Log("warp (5s): off - it could not start (the warp: line further up says why)");
    else
        Log("warp (5s): %lld of %llu pairs warped, %lld skipped (no depth / camera %lld, depth size changed %lld, not a "
            "left-right pair %lld, reset / teleport %lld), %lld other-car passes", a, pairs, s, d, z, p, j, oc);
}

// HEAD MOVE (2026-11-16): the moved picture kept the older eye's whole head pose, position too. The compositor turns it
// for the head's rotation, but a head that moves a few millimetres between frames shifts the dash (half a metre away)
// by several pixels - every other frame per eye, so the dash looked fuzzy (GrayHorizon). Now the older eye's head position at
// this frame is worked out from the new eye's own move over its last two frames (the game's eye cameras, in its base
// camera's axes: half of it is this eye's move since its frame), the warp's camera goes there and the picture is
// submitted with that position (orientation as drawn). (Taking the step between the eyes from the tracked views
// instead doubled the dash: a steady 11 mm/frame forward bias.) gh6vr.ini warp_head_move=0 turns it off (re-read
// every 5 s).
XrVector3f g_warpKPos;
bool g_warpKPosOk;

// Release the left swapchain image WarpKeep kept acquired (after any work on it was queued).
void WarpRelease()
{
    g_warp.plainLate = false;   // (a pair without its right eye: the left plain image stays the previous one)
    if (!g_warp.held) return;
    g_warp.held = false;
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    p_xrReleaseSwapchainImage(g_swap[0].h, &ri);
}

// 3x3 in doubles, row vectors (v * M), for the transforms below
struct M3 { double m[3][3]; };
struct V3 { double v[3]; };
M3 RowsOf(const float* r9) { M3 a; for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) a.m[r][c] = r9[r * 3 + c]; return a; }
M3 Tr(const M3& a) { M3 t; for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) t.m[r][c] = a.m[c][r]; return t; }
M3 Mul(const M3& a, const M3& b)
{
    M3 o;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) o.m[r][c] = a.m[r][0] * b.m[0][c] + a.m[r][1] * b.m[1][c] + a.m[r][2] * b.m[2][c];
    return o;
}
V3 Mul(const V3& v, const M3& a)
{
    V3 o;
    for (int c = 0; c < 3; c++) o.v[c] = v.v[0] * a.m[0][c] + v.v[1] * a.m[1][c] + v.v[2] * a.m[2][c];
    return o;
}
V3 Sub(const double* a, const double* b) { return {{a[0] - b[0], a[1] - b[1], a[2] - b[2]}}; }
V3 Sub(const V3& a, const V3& b) { return {{a.v[0] - b.v[0], a.v[1] - b.v[1], a.v[2] - b.v[2]}}; }
void Pack(float (*dst)[4], const M3& a, const V3& t)
{
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) dst[r][c] = float(a.m[r][c]);
        dst[r][3] = float(t.v[r]);
    }
}

// At the right eye's frame (e1), before the pair is submitted: the kept left picture, moved to e1's moment, into the
// left swapchain image still acquired from the left frame. False = not this pair (the left picture as rendered is
// shown). The caller releases the image (WarpRelease) either way.
// Half rate: e1 is the eye just drawn (either one), the kept picture is the other eye's from the game frame before, and
// it goes into an image of that eye's swapchain acquired (and released) here.
bool WarpApply(const EyeRender& e1)
{
    Warp& w = g_warp;
    const bool half = g_halfPace;
    const int ke = half ? (e1.eye == 1 ? 0 : 1) : 0;   // the kept eye
    if (!w.have[ke] || (!half && !w.held)) return false;
    w.have[ke] = false;
    if (DxOutsideCam() == 3) return false;   // forzavista (GrayHorizon 2026-12-09): no warp - the pictures as rendered
    const EyeRender& e0 = w.eyeK[ke];
    if ((half ? e1.eye == e0.eye : (e1.eye != 1 || e0.eye != 0)) || e1.frameNo != e0.frameNo + 1 || (e1.camValid & 7) != 7) {
        w.skipped++;
        w.skipPair++;
        return false;
    }
    V3 carMove = Sub(e1.carPos, e0.carPos);
    double moved = sqrt(carMove.v[0] * carMove.v[0] + carMove.v[1] * carMove.v[1] + carMove.v[2] * carMove.v[2]);
    if (moved > 5.0) {   // a reset / teleport, not driving
        w.skipped++;
        w.skipJump++;
        return false;
    }
    // conventions (EyeRender): eye = (world - camPos) * Mc;  car-local = (world - carPos) * Rc^T
    M3 Mc = RowsOf(e0.camRot), Rc0 = RowsOf(e0.carRot), Rc1 = RowsOf(e1.carRot);
    // the target camera (Mt, pt): eye 0's place relative to its base camera, put on e1's base camera. Without the
    // bases: relative to the car body instead.
    M3 Mt;
    V3 pt;
    bool bases = (e0.camValid & 8) && (e1.camValid & 8);
    if (bases) {
        M3 Mb0 = RowsOf(e0.baseRot), Mb1 = RowsOf(e1.baseRot);
        M3 H = Mul(Tr(Mb0), Mc);                                 // base -> eye
        V3 h = Mul(Sub(e0.basePos, e0.camPos), Mc);
        Mt = Mul(Mb1, H);
        V3 hw = Mul(h, Tr(Mt));
        pt = {{e1.basePos[0] - hw.v[0], e1.basePos[1] - hw.v[1], e1.basePos[2] - hw.v[2]}};
    } else {
        Mt = Mul(Mul(Tr(Rc1), Rc0), Mc);
        V3 eloc = Mul(Sub(e0.camPos, e0.carPos), Tr(Rc0));
        V3 ew = Mul(eloc, Rc1);
        pt = {{e1.carPos[0] + ew.v[0], e1.carPos[1] + ew.v[1], e1.carPos[2] + ew.v[2]}};
    }
    {   // Camera jump guard (2026-12-09, GrayHorizon: "the whole frame was out of place ... all in the left eye", heard from other
        // players too, never reproduced): the kept picture is moved by the game camera's step between the two frames. A
        // step that is not driving - a camera cut (cinematic shots, a change of view), or a pose wrong for one frame -
        // moved the whole left picture with it. A step that turns more than 4 degrees, or moves the camera more than
        // 0.5 m differently from the car, in one frame: this pair goes unwarped (the left picture as rendered).
        M3 R = Mul(Mt, Tr(Mc));
        double tr = (R.m[0][0] + R.m[1][1] + R.m[2][2] - 1.0) * 0.5;
        double turn = acos(tr > 1.0 ? 1.0 : tr < -1.0 ? -1.0 : tr) * 57.29578;
        V3 camMove = Sub(pt.v, e0.camPos);
        V3 off = Sub(camMove, carMove);
        double odd = sqrt(off.v[0] * off.v[0] + off.v[1] * off.v[1] + off.v[2] * off.v[2]);
        if (turn > 4.0 || odd > 0.5) {
            static LONG nLog;
            if (InterlockedIncrement(&nLog) <= 40)
                Log("warp: camera jump - turned %.1f deg, moved %.2f m off the car's own move (car %.2f m) between frames %llu and %llu%s: "
                    "that pair not warped", turn, odd, moved, (unsigned long long)e0.frameNo, (unsigned long long)e1.frameNo,
                    bases ? "" : " (no base cameras)");
            w.skipped++;
            w.skipJump++;
            return false;
        }
    }
    if (half && bases) {
        // head move (see g_warpKPos): half the new eye's own move in its base camera's axes over its last two frames
        static ULONGLONG hmAt;
        static bool hmOn = true;
        static EyeRender lastE[2];
        static bool haveLastE[2];
        ULONGLONG nowH = GetTickCount64();
        if (!hmAt || nowH - hmAt >= 5000) {
            hmAt = nowH;
            wchar_t ini[MAX_PATH];
            XrSettingsPath(ini);
            bool on = GetPrivateProfileIntW(L"settings", L"warp_head_move", 1, ini) != 0;
            static bool said;
            if (on != hmOn || !said) said = true, Log("warp: head move %s (warp_head_move)", on ? "on" : "OFF");
            hmOn = on;
        }
        const int ne = 1 - ke;
        M3 Mb1 = RowsOf(e1.baseRot);
        auto baseLocal = [](const EyeRender& e, const M3& Mb) { return Mul(Sub(e.camPos, e.basePos), Mb); };
        const EyeRender& P = lastE[ne];
        if (hmOn && haveLastE[ne] && P.frameNo + 2 == e1.frameNo && (P.camValid & 8)) {
            V3 a = baseLocal(e1, Mb1), b = baseLocal(P, RowsOf(P.baseRot));
            double q[3];
            for (int k2 = 0; k2 < 3; k2++) q[k2] = 0.5 * (a.v[k2] - b.v[k2]);
            if (q[0] * q[0] + q[1] * q[1] + q[2] * q[2] < 0.05 * 0.05) {   // (more than 5 cm a frame: not a head move)
                // world = basePos + q * Tr(Mb) (base-local = (world - basePos) * Mb)
                for (int j2 = 0; j2 < 3; j2++) pt.v[j2] += q[0] * Mb1.m[j2][0] + q[1] * Mb1.m[j2][1] + q[2] * Mb1.m[j2][2];
                g_warpKPos = {e0.rpx + 0.5f * (e1.rpx - P.rpx), e0.rpy + 0.5f * (e1.rpy - P.rpy), e0.rpz + 0.5f * (e1.rpz - P.rpz)};
                g_warpKPosOk = true;
            }
        }
        lastE[e1.eye] = e1;
        haveLastE[e1.eye] = true;
    }
    // a world position minus the target camera's, in doubles (world coordinates are large)
    auto rel = [&](const double* p) { return V3{{p[0] - pt.v[0], p[1] - pt.v[1], p[2] - pt.v[2]}}; };
    struct K52 { float A[3][4], B[3][4], E[3][4], tan[4], rs[4], os[4], misc[4]; } k{};
    static_assert(sizeof(K52) == 52 * 4, "root constants");
    Pack(k.A, Mul(Tr(Mc), Mt), Mul(rel(e0.camPos), Mt));                                    // static world
    Pack(k.B, Mul(Tr(Mc), Tr(Rc0)), Mul(Sub(e0.camPos, e0.carPos), Tr(Rc0)));               // eye -> player car
    Pack(k.E, Mul(Rc1, Mt), Mul(rel(e1.carPos), Mt));                                        // player car -> target
    DxOwnBox(k.B, k.E);   // chase view: a big vehicle's measured box (2026-11-24)
    // bumper camera (2026-12-09): no car in view - the car box reached ~0.7 m ahead of the bumper and moved the road and
    // plants there with the car, as DLSS / FSR / TAA did before (they have no car box there now). Moved far off: no pixel
    // falls inside it (the other-car passes take the own car from A, not from this).
    if (DxOutsideCam() >= 2) k.B[0][3] += 1.0e4f;   // (3: forzavista, the same)
    k.tan[0] = e0.tanL, k.tan[1] = e0.tanR, k.tan[2] = e0.tanU, k.tan[3] = e0.tanD;
    k.rs[0] = float(w.rw), k.rs[1] = float(w.rh), k.rs[2] = 1.f / float(w.rw), k.rs[3] = 1.f / float(w.rh);
    k.os[0] = float(g_ow), k.os[1] = float(g_oh), k.os[2] = 1.f / float(g_ow), k.os[3] = 1.f / float(g_oh);
    k.misc[0] = e0.jitNdc[0], k.misc[1] = e0.jitNdc[1], k.misc[2] = e0.camNear, k.misc[3] = -DxChaseApronScale();   // 0: no apron; -s: apron, size s
    if (DxOutsideCam() == 1 && k.misc[3] == 0.f) k.misc[3] = -0.25f;   // hood: the road test (RoadLikeW), no apron
    if (DxOutsideCam() == 2 && k.misc[3] == 0.f) k.misc[3] = -0.4f;    // bumper: the near road not moved

    // layers: this frame's HUD layer for the kept eye (none now, but the kept frame had it: the picture as rendered stays)
    const bool lay = w.layered[ke];
    ID3D12Resource* hud = nullptr;
    if (lay && w.kHud[ke]) {
        unsigned hw = 0, hh = 0;
        hud = DxHudLayer(&hw, &hh);
        // (any size: FH3's layer is at the game's size with an upscaler on, and the warp scales it - 2026-11-16)
        if (!hud) {
            w.skipped++;
            w.skipHud++;
            return false;
        }
        if (hud != w.hudFor[ke]) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            DXGI_FORMAT hf = hud->GetDesc().Format;
            sv.Format = hf == DXGI_FORMAT_R10G10B10A2_UNORM ? hf : g_fmt;   // FH3's HUD layer is R10G10B10A2
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sv.Texture2D.MipLevels = 1;
            D3D12_CPU_DESCRIPTOR_HANDLE h = w.heap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += SIZE_T(16 * ke + 4) * w.inc;
            g_dev->CreateShaderResourceView(hud, &sv, h);
            w.hudFor[ke] = hud;
        }
    }
    // fresh tags: this frame's tag layer (the eye just rendered)
    ID3D12Resource* tagN = lay ? DxTagLayerNow() : nullptr;
    if (tagN && tagN != w.tagNFor[ke]) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = tagN->GetDesc().Format;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = w.heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(16 * ke + 5) * w.inc;
        g_dev->CreateShaderResourceView(tagN, &sv, h);
        w.tagNFor[ke] = tagN;
    }
    // a point in eye space -> output pixels of the kept eye's picture (as the flow shader does)
    double tanXY[2] = {0, 0}, tanZ = 1;   // the last point's tangents and depth along the view axis
    auto toPx = [&](const V3& pe, float* px) {
        if (!(pe.v[2] > 0.2)) return false;
        double xx = pe.v[0] / pe.v[2], yy = pe.v[1] / pe.v[2];
        tanXY[0] = xx, tanXY[1] = yy, tanZ = pe.v[2];
        double nx = (2 * xx - (e0.tanR - e0.tanL)) / (e0.tanL + e0.tanR), ny = (2 * yy - (e0.tanU - e0.tanD)) / (e0.tanU + e0.tanD);
        px[0] = float((nx * 0.5 + 0.5) * g_ow), px[1] = float((0.5 - ny * 0.5) * g_oh);
        return true;
    };
    constexpr int kTagMax = 32;   // cars with a tag place in one warp (the arrays in the shader)
    struct LayK { float tk[4], tn[4], R[3][4], tanN[4], car[kTagMax][4], carN[kTagMax][4], box[kTagMax][4], cb[4], K[3][4], O[3][4]; } lk{};
    bool cenOk = false;   // the field of label middles is made this frame
    M3 tagR{};        // fresh tags: the kept eye's moved camera -> the new eye's camera
    V3 tagT{};
    static_assert(sizeof(LayK) <= 2048, "layer constants block");
    if (lay) {
        float sb = e0.hudDepthB;
        if (g_perEye && g_hudMode != 0) sb += e0.hudB * g_hudShift;
        lk.tk[0] = 1.f, lk.tk[1] = hud ? 1.f : 0.f, lk.tk[2] = floorf(sb * 0.5f * float(g_ow) + 0.5f), lk.tk[3] = float(DxHudLayerAlpha());
        if (tagN) {
            // the kept eye's moved camera (Mt, pt) -> the new eye's camera, this frame
            M3 Mc1 = RowsOf(e1.camRot);
            V3 dT{{pt.v[0] - e1.camPos[0], pt.v[1] - e1.camPos[1], pt.v[2] - e1.camPos[2]}};
            // The step between the two cameras: none by default (build 9). With mark_fix the game camera keeps the game's
            // own position in every frame and only the render camera goes to the eye (camhook), and the game places its
            // tags from the game camera - so both eyes' tags are projected from one and the same point, and going from
            // one eye's layer to the other's is a turn only. Build 8 added the eye-to-eye step at the tag's distance:
            // every tag sat a few pixels off (GrayHorizon). gh6vr.ini warp_tag_step (0..100 percent of that step, re-read
            // every 5 s) for testing.
            static ULONGLONG stepAt;
            static float stepK;
            {
                ULONGLONG nowS = GetTickCount64();
                if (!stepAt || nowS - stepAt >= 5000) {
                    stepAt = nowS;
                    wchar_t ini[MAX_PATH];
                    XrSettingsPath(ini);
                    int pc = int(GetPrivateProfileIntW(L"settings", L"warp_tag_step", 0, ini));
                    float kNew = float(pc < 0 ? 0 : pc > 100 ? 100 : pc) * 0.01f;
                    if (kNew != stepK) Log("warp layers: warp_tag_step %d%% of the step between the eyes", int(kNew * 100.f + 0.5f));
                    stepK = kNew;
                }
            }
            lk.tn[2] = 0.f;
            for (int c = 0; c < 3; c++) dT.v[c] *= double(stepK);
            tagR = Mul(Tr(Mt), Mc1);
            tagT = Mul(dT, Mc1);
            Pack(lk.R, tagR, tagT);
            lk.tanN[0] = e1.tanL, lk.tanN[1] = e1.tanR, lk.tanN[2] = e1.tanU, lk.tanN[3] = e1.tanD;
            lk.tn[1] = 1.f;
            cenOk = WarpCen(tagN);
            lk.tn[3] = cenOk ? 1.f : 0.f;
            w.cenSeq++;
            lk.cb[0] = 0.f, lk.cb[1] = lk.cb[2] = -1.f, lk.cb[3] = 0.f;
            Pack(lk.K, Mul(Tr(Mc), Mc1), V3{});   // the kept eye's camera as drawn -> the new eye's now
            if (cenOk) {
                // the bands: this frame's boxes of the new eye go into its other band; its latest one is then two
                // frames old if it was written two warp frames ago, the kept eye's latest one frame old
                const int ne = half ? 1 - ke : 1;
                const int gOld = w.cenGen[ne], gNew = 1 - gOld;
                lk.cb[0] = float(ne * 2 + gNew);
                if (w.cenAt[ne][gOld] && w.cenAt[ne][gOld] + 2 == w.cenSeq) {
                    lk.cb[1] = float(ne * 2 + gOld);
                    Pack(lk.O, Mul(Tr(Mc), RowsOf(w.cenRot[ne][gOld])), V3{});   // ... -> the new eye's two frames ago
                    lk.cb[3] = 1.f;
                }
                if (w.cenAt[ke][w.cenGen[ke]] && w.cenAt[ke][w.cenGen[ke]] + 1 == w.cenSeq) lk.cb[2] = float(ke * 2 + w.cenGen[ke]);
                w.cenGen[ne] = gNew;
                w.cenAt[ne][gNew] = w.cenSeq;
                memcpy(w.cenRot[ne][gNew], e1.camRot, sizeof(e1.camRot));
            }
            w.fresh++;
        }
    }
    int nTagCars = 0;
    uint32_t idx = w.heldIdx;
    if (half) {   // the older eye's swapchain: a new image for the moved picture
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        if (!Check(p_xrAcquireSwapchainImage(g_swap[ke].h, nullptr, &idx), "acquire warp eye")) return false;
        if (!Check(p_xrWaitSwapchainImage(g_swap[ke].h, &wi), "wait warp eye")) {
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            p_xrReleaseSwapchainImage(g_swap[ke].h, &ri);
            return false;
        }
    }
    int slot = int(g_copyCount++ % kFrames);
    if (g_fence->GetCompletedValue() < g_fenceVal[slot]) {
        g_fence->SetEventOnCompletion(g_fenceVal[slot], g_fenceEvt);
        if (WaitForSingleObject(g_fenceEvt, 1000) != WAIT_OBJECT_0 && g_fence->GetCompletedValue() < g_fenceVal[slot]) {
            static volatile LONG late;   // GitHub #27 test: the allocator is reset below while the GPU may still run it
            if (InterlockedIncrement(&late) <= 5) Log("list check: the warp's list - its allocator was still in use after 1 s (GPU at %llu, needs %llu) - reused anyway", g_fence->GetCompletedValue(), g_fenceVal[slot]);
        }
    }
    XrResetList(slot, "the warp's list");
    const D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12DescriptorHeap* heaps[] = {w.heap};
    g_list->SetDescriptorHeaps(1, heaps);
    g_list->SetComputeRootSignature(w.rs);
    D3D12_GPU_DESCRIPTOR_HANDLE tWarp = w.heap->GetGPUDescriptorHandleForHeapStart();
    tWarp.ptr += 16ull * UINT64(ke) * w.inc;
    D3D12_GPU_DESCRIPTOR_HANDLE tFlow = tWarp;
    tFlow.ptr += 8ull * w.inc;
    const D3D12_GPU_VIRTUAL_ADDRESS cbAt = w.cb->GetGPUVirtualAddress() + 2048ull * UINT64(slot);
    g_list->SetComputeRootConstantBufferView(2, cbAt);
    Barrier(w.depth[ke], D3D12_RESOURCE_STATE_COPY_DEST, kSrv);
    // flow: the static world and the player's car, then one pass per other car found in both frames
    g_list->SetPipelineState(w.psoFlow);
    g_list->SetComputeRoot32BitConstants(0, 52, &k, 0);
    g_list->SetComputeRootDescriptorTable(1, tFlow);
    g_list->Dispatch((w.rw + 7) / 8, (w.rh + 7) / 8, 1);
    int nCars = 0;
    float keepA[3][4], ownB[3][4];
    memcpy(keepA, k.A, sizeof(keepA));
    memcpy(ownB, k.B, sizeof(ownB));
    DxOwnCarIntoA(ownB, k.A);   // the other-car passes skip the player's own vehicle (2026-11-23)
    for (int i = 0; i < e0.nCars && i < kOtherCars; i++) {
        int j = -1;
        for (int q = 0; q < e1.nCars && q < kOtherCars; q++)
            if (e1.ocId[q] == e0.ocId[i]) j = q;
        if (j < 0) continue;
        V3 m = Sub(e1.ocPos[j], e0.ocPos[i]);
        if (m.v[0] * m.v[0] + m.v[1] * m.v[1] + m.v[2] * m.v[2] > 9.0) continue;   // respawned / another car in the object
        M3 Ro0 = RowsOf(e0.ocRot[i]), Ro1 = RowsOf(e1.ocRot[j]);
        Pack(k.B, Mul(Tr(Mc), Tr(Ro0)), Mul(Sub(e0.camPos, e0.ocPos[i]), Tr(Ro0)));
        Pack(k.E, Mul(Ro1, Mt), Mul(rel(e1.ocPos[j]), Mt));
        DxOcBox(e0.ocId[i], k.B, k.E);   // a bus / a trailer: its measured box (2026-11-23)
        k.misc[3] = 1.f;
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = w.flow;
        g_list->ResourceBarrier(1, &ub);
        g_list->SetComputeRoot32BitConstants(0, 52, &k, 0);
        g_list->Dispatch((w.rw + 7) / 8, (w.rh + 7) / 8, 1);
        nCars++;
    }
    memcpy(k.A, keepA, sizeof(keepA));
    // layers: every listed car's roof point on the screen, in the kept picture and where the warp puts it (also cars
    // too far for a flow pass of their own, and cars behind a wall: a tag shows through). The tag's place round that
    // point: a size on the screen, stretched off-axis as the flat projection stretches everything (1 + tan^2), plus
    // the tag's height over the roof, which grows close up.
    struct TagCar { float z, car[4], carN[4], box[4]; };
    static TagCar tcs[kTagCars];   // (one thread: the frame submit)
    int nTc = 0;
    for (int i = 0; lay && i < e0.nTag && i < kTagCars; i++) {
        int j = -1;
        for (int q = 0; q < e1.nTag && q < kTagCars; q++)
            if (e1.tcId[q] == e0.tcId[i]) { j = q; break; }
        if (j < 0) continue;
        const double kRoof = 2.1;   // the tag's height over the car's origin (ground level), measured in a screenshot
        double a0[3], a1[3];
        for (int c = 0; c < 3; c++)
            a0[c] = double(e0.tcPos[i][c]) + kRoof * e0.tcUp[i][c], a1[c] = double(e1.tcPos[j][c]) + kRoof * e1.tcUp[j][c];
        float p0[2], p1[2];
        if (!toPx(Mul(rel(a1), Mt), p1)) continue;
        const double z1 = tanZ;   // the tag's distance along the kept eye's moved view axis
        const double tx1 = tanXY[0], ty1 = tanXY[1];
        if (!toPx(Mul(Sub(a0, e0.camPos), Mc), p0)) continue;
        if (p0[0] < -0.3f * g_ow || p0[0] > 1.3f * g_ow || p0[1] < -0.3f * g_oh || p0[1] > 1.6f * g_oh) continue;   // not in view
        if (fabsf(p1[0] - p0[0]) > 0.25f * g_ow || fabsf(p1[1] - p0[1]) > 0.25f * g_oh) continue;                 // respawned
        double sx = 1.0 + tanXY[0] * tanXY[0], sy = 1.0 + tanXY[1] * tanXY[1];
        double pxX = double(g_ow) / (e0.tanL + e0.tanR), pxY = double(g_oh) / (e0.tanU + e0.tanD);
        // the tag itself: about 0.05 of the picture height wide and 0.01 high (measured), longer names wider; and the
        // point is a guess to within some 0.6 m (taller cars carry it higher)
        double lim = 0.5 * double(g_oh);
        TagCar& t = tcs[nTc++];
        t.z = float(tanZ);
        t.box[0] = float(min(lim, 0.080 * g_oh * sx + 0.6 / tanZ * pxX));   // (0.055 until build 12: room for long names)
        t.box[1] = float(min(lim, 0.020 * g_oh * sy + 0.6 / tanZ * pxY));
        t.box[2] = t.box[1];
        t.box[3] = float(z1);
        t.car[0] = p0[0], t.car[1] = p0[1], t.car[2] = p1[0] - p0[0], t.car[3] = p1[1] - p0[1];
        // the same place in the new eye's picture (its tag layer), and the label's size there against here: the game
        // sizes a label by the car's distance and draws it flat on each eye's picture, so it is larger the further
        // from that picture's middle - by the ratio of the distances along the two view axes
        t.carN[0] = t.carN[1] = -1.0e6f, t.carN[2] = t.carN[3] = 0.f;
        if (tagN) {
            V3 rk{{tx1 * z1, ty1 * z1, z1}};
            V3 q = Mul(rk, tagR);
            for (int c = 0; c < 3; c++) q.v[c] += tagT.v[c];
            if (q.v[2] > 0.2) {
                double qx = q.v[0] / q.v[2], qy = q.v[1] / q.v[2];
                double nx = (2 * qx - (e1.tanR - e1.tanL)) / (e1.tanL + e1.tanR), ny = (2 * qy - (e1.tanU - e1.tanD)) / (e1.tanU + e1.tanD);
                double sc = z1 / q.v[2];
                sc = sc < 0.5 ? 0.5 : sc > 2.0 ? 2.0 : sc;
                t.carN[0] = float((nx * 0.5 + 0.5) * g_ow), t.carN[1] = float((0.5 - ny * 0.5) * g_oh);
                t.carN[2] = float(t.box[0] * sc), t.carN[3] = float(t.box[1] * sc);
            }
        }
    }
    std::sort(tcs, tcs + nTc, [](const TagCar& a, const TagCar& b) { return a.z < b.z; });   // nearest first
    if (g_eyeDumpWarp && ke == 0) {
        // frame capture: this moved picture's tag places, to lay over gh6vr_game_N.raw (which tag had a car?)
        Log("warp capture: %d tag place(s), %d car(s) listed in the kept frame, %d in this one; fresh tag layer %d; picture %ux%u",
            nTc, e0.nTag, e1.nTag, int(tagN != nullptr), g_ow, g_oh);
        for (int i = 0; i < nTc; i++)
            Log("warp capture: place %d - z %.1f m, at %.0f %.0f (kept %.0f %.0f), half size %.0f x %.0f, in the new eye's picture "
                "%.0f %.0f half %.0f x %.0f", i, tcs[i].z, tcs[i].car[0] + tcs[i].car[2], tcs[i].car[1] + tcs[i].car[3], tcs[i].car[0],
                tcs[i].car[1], tcs[i].box[0], tcs[i].box[1], tcs[i].carN[0], tcs[i].carN[1], tcs[i].carN[2], tcs[i].carN[3]);
        for (int i = 0; i < e1.nTag && i < kTagCars; i++) {
            float pp[2];
            V3 a{{double(e1.tcPos[i][0]), double(e1.tcPos[i][1]), double(e1.tcPos[i][2])}};
            double dx = a.v[0] - e1.camPos[0], dy = a.v[1] - e1.camPos[1], dz = a.v[2] - e1.camPos[2];
            bool vis = toPx(Mul(rel(a.v), Mt), pp);
            Log("warp capture: listed car %d id %llx - %.1f m away, origin at %.0f %.0f%s", i, e1.tcId[i], sqrt(dx * dx + dy * dy + dz * dz),
                vis ? pp[0] : -1.f, vis ? pp[1] : -1.f, vis ? "" : " (behind)");
        }
    }
    for (int i = 0; i < nTc && nTagCars < kTagMax; i++, nTagCars++) {
        memcpy(lk.car[nTagCars], tcs[i].car, sizeof(tcs[i].car));
        memcpy(lk.carN[nTagCars], tcs[i].carN, sizeof(tcs[i].carN));
        memcpy(lk.box[nTagCars], tcs[i].box, sizeof(tcs[i].box));
    }
    {
        static ULONGLONG lastTagLog;
        ULONGLONG nowT = GetTickCount64();
        if (lay && nowT - lastTagLog >= 5000) {
            lastTagLog = nowT;
            Log("warp layers: %d car(s) with a tag place this frame (of %d listed in the kept frame, %d in this one)", nTagCars,
                e0.nTag, e1.nTag);
        }
    }
    lk.tn[0] = float(nTagCars);
    memcpy(w.cbMap + 2048 * slot, &lk, sizeof(lk));
    if (lay) {
        Barrier(w.tag[ke], D3D12_RESOURCE_STATE_COPY_DEST, kSrv);
        if (hud) Barrier(hud, D3D12_RESOURCE_STATE_RENDER_TARGET, kSrv);
        if (tagN) Barrier(tagN, D3D12_RESOURCE_STATE_RENDER_TARGET, kSrv);
        w.lay++;
    }
    if (cenOk) {
        // the labels' boxes: per 16x16 texels -> A, then grown 16 times (A -> B -> A ...), the last pass B -> A
        // handing boxes to the cells beside them
        D3D12_GPU_DESCRIPTOR_HANDLE tc = w.heap->GetGPUDescriptorHandleForHeapStart();
        tc.ptr += 32ull * w.inc;
        D3D12_GPU_DESCRIPTOR_HANDLE tAB = tc, tBA = tc;
        tAB.ptr += 8ull * w.inc;
        tBA.ptr += 16ull * w.inc;
        const UINT gx = (w.cw + 7) / 8, gy = (w.ch + 7) / 8;
        g_list->SetPipelineState(w.psoCen[0]);
        g_list->SetComputeRootDescriptorTable(1, tc);
        g_list->Dispatch(gx, gy, 1);
        Barrier(w.cenA, kUav, kSrv);
        for (int k = 0; k < 8; k++) {
            g_list->SetPipelineState(w.psoCen[1]);
            g_list->SetComputeRootDescriptorTable(1, tAB);
            g_list->Dispatch(gx, gy, 1);
            Barrier(w.cenA, kSrv, kUav);
            Barrier(w.cenB, kUav, kSrv);
            g_list->SetPipelineState(w.psoCen[k == 7 ? 2 : 1]);
            g_list->SetComputeRootDescriptorTable(1, tBA);
            g_list->Dispatch(gx, gy, 1);
            Barrier(w.cenB, kSrv, kUav);
            Barrier(w.cenA, kUav, kSrv);
        }
        // each label's centre of mass: A -> B, then into A's band + 4
        g_list->SetPipelineState(w.psoCen[3]);
        g_list->SetComputeRootDescriptorTable(1, tAB);
        g_list->Dispatch(gx, gy, 1);
        Barrier(w.cenA, kSrv, kUav);
        Barrier(w.cenB, kUav, kSrv);
        g_list->SetPipelineState(w.psoCen[4]);
        g_list->SetComputeRootDescriptorTable(1, tBA);
        g_list->Dispatch(gx, gy, 1);
        Barrier(w.cenB, kSrv, kUav);
        Barrier(w.cenA, kUav, kSrv);
    }
    Barrier(w.flow, kUav, kSrv);
    Barrier(w.src[ke], D3D12_RESOURCE_STATE_COPY_DEST, kSrv);
    g_list->SetPipelineState(w.psoWarp);
    g_list->SetComputeRootDescriptorTable(1, tWarp);
    g_list->Dispatch((g_ow + 7) / 8, (g_oh + 7) / 8, 1);
    if (lay) {
        Barrier(w.tag[ke], kSrv, D3D12_RESOURCE_STATE_COPY_DEST);
        if (hud) Barrier(hud, kSrv, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (tagN) Barrier(tagN, kSrv, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (cenOk) Barrier(w.cenA, kSrv, kUav);
    Barrier(w.out, kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (g_eyeDumpWarp && ke == 0) {   // frame capture: this moved picture (see CopyBackBuffer)
        g_eyeDumpWarp = false;
        EyeDumpCopy(w.out, 1);
    }
    ID3D12Resource* img = g_swap[ke].images[idx].texture;
    GhDescOnce("warp output (copied whole into the headset image)", w.out);   // GitHub #27: CopyResource needs the same size + format family
    GhDescOnce(ke ? "warp's headset image, right eye" : "warp's headset image, left eye", img);
    Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    g_list->CopyResource(img, w.out);
    Barrier(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    // trim preview (the Trim page): the moved picture is made from the game's layers, not the kept image - its edges too
    // (2026-12-04: without this the black came on every other frame at half rate - a flicker)
    if (g_trimPrevOn && g_fx.eyeRtvHeap) ::TrimPreviewRecord(ke, idx);
    // hud_panels_in_eye: the moved picture is made from the game's layers - the panels drawn over it again, from the pose it
    // goes to the runtime with (SubmitStereoEye: the kept eye's, half rate with g_warpKPos's head move)
    PanelsIntoEye(ke, idx, XrPosef{{e0.rqx, e0.rqy, e0.rqz, e0.rqw}, half && g_warpKPosOk ? g_warpKPos : XrVector3f{e0.rpx, e0.rpy, e0.rpz}},
                  e0.tanL, e0.tanR, e0.tanU, e0.tanD);
    Barrier(w.out, D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);
    Barrier(w.src[ke], kSrv, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(w.flow, kSrv, kUav);
    Barrier(w.depth[ke], kSrv, D3D12_RESOURCE_STATE_COPY_DEST);
    // plain views: the warped picture into the runtime's view (full rate: the left redraw that waited; half rate: again,
    // over the redraw its own frame made)
    XrPosef to{{e1.wqx, e1.wqy, e1.wqz, e1.wqw}, g_warpKPosOk ? g_warpKPos : XrVector3f{e0.rpx, e0.rpy, e0.rpz}};   // (half_one_pose, xrhook)
    bool plainAcq = (half ? g_plain : w.plainLate) && PlainRecord(img, ke, idx, e0, half && OnePoseOn() ? &to : nullptr);
    w.plainLate = false;
    if (XrCloseList("the warp's list (eye moved + plain views)")) {   // GitHub #27
        ID3D12CommandList* lists[] = {g_list};
        g_queue->ExecuteCommandLists(1, lists);
        GhDevCheck("the warp's list (eye moved + plain views)");
    }
    g_fenceVal[slot] = g_fenceNext++;
    g_queue->Signal(g_fence, g_fenceVal[slot]);
    if (half) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        p_xrReleaseSwapchainImage(g_swap[ke].h, &ri);
    }
    if (plainAcq) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        p_xrReleaseSwapchainImage(g_plainSwap[ke].h, &ri);
        g_plainHave[ke] = true;
    }
    w.applied++;
    w.cars += nCars;
    if (w.applied <= 3 || w.applied % 5000 == 0)
        Log("warp: %s %lld - the car moved %.3f m between the eyes, %d other car(s) moved by their own, %s (%lld skipped so far)",
            half ? (ke ? "half rate, right eye moved, frame" : "half rate, left eye moved, frame") : "pair",
            w.applied, moved, nCars, bases ? "eye carried on the base camera" : "no base camera: eye carried with the car body", w.skipped);
    return true;
}

// Plain views, a pair the warp did not move (skipped): the left picture as rendered still goes into the left plain image,
// before the pair is submitted (called right before WarpRelease).
void WarpPlainLate()
{
    Warp& w = g_warp;
    if (!w.plainLate || !w.held) {
        w.plainLate = false;
        return;
    }
    w.plainLate = false;
    int slot = int(g_copyCount++ % kFrames);
    if (g_fence->GetCompletedValue() < g_fenceVal[slot]) {
        g_fence->SetEventOnCompletion(g_fenceVal[slot], g_fenceEvt);
        if (WaitForSingleObject(g_fenceEvt, 1000) != WAIT_OBJECT_0 && g_fence->GetCompletedValue() < g_fenceVal[slot]) {
            static volatile LONG late;   // GitHub #27 test: the allocator is reset below while the GPU may still run it
            if (InterlockedIncrement(&late) <= 5) Log("list check: the late plain-views list - its allocator was still in use after 1 s (GPU at %llu, needs %llu) - reused anyway", g_fence->GetCompletedValue(), g_fenceVal[slot]);
        }
    }
    XrResetList(slot, "the late plain-views list");
    bool acq = PlainRecord(g_swap[0].images[w.heldIdx].texture, 0, w.heldIdx, w.eyeK[0]);
    if (XrCloseList("the warp's late plain-views list")) {   // GitHub #27
        ID3D12CommandList* lists[] = {g_list};
        g_queue->ExecuteCommandLists(1, lists);
        GhDevCheck("the warp's late plain-views list");
    }
    g_fenceVal[slot] = g_fenceNext++;
    g_queue->Signal(g_fence, g_fenceVal[slot]);
    if (acq) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        p_xrReleaseSwapchainImage(g_plainSwap[0].h, &ri);
        g_plainHave[0] = true;
    }
}
