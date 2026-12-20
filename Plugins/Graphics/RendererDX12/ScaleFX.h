R"hlsl(
/*
   ScaleFX by Sp00kyFox, 2017-03-01, ported to PPSSPP
   HLSL 3x sprite adaptation (PPSSPP defaults)

   ScaleFX is an edge interpolation algorithm specialized in pixel art. It
   interpolates edges up to level 6 and makes smooth transitions between
   different slopes, using only colors present in the original.

   Copyright (c) 2016 Sp00kyFox - ScaleFX@web.de

   Permission is hereby granted, free of charge, to any person obtaining a copy
   of this software and associated documentation files (the "Software"), to deal
   in the Software without restriction, including without limitation the rights
   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
   copies of the Software, and to permit persons to whom the Software is
   furnished to do so, subject to the following conditions:

   The above copyright notice and this permission notice shall be included in
   all copies or substantial portions of the Software.

   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
   THE SOFTWARE.
*/


// Compare visible colors, not the hidden RGB of transparent texels. Keep
// opacity edges even for black sprites; opaque colors use the original metric.
float SfxDistance(float4 a, float4 b) {
    float r = 0.5 * (a.r + b.r);
    float3 d = a.rgb - b.rgb;
    float3 c = float3(2.0 + r, 4.0, 3.0 - r);
    return max(abs(a.a - b.a), min(a.a, b.a) * sqrt(dot(c * d, d)) / 3.0);
}

float4 Metric(int2 p) {
    float4 E = Read(p);
    return float4(SfxDistance(E, Read(p + int2(-1, -1))), SfxDistance(E, Read(p + int2(0, -1))),
                  SfxDistance(E, Read(p + int2(1, -1))), SfxDistance(E, Read(p + int2(1, 0))));
}

// Threshold 0.5, including antialiased edges. Encode sqrt for 8-bit storage.
float SfxStrength(float d, float2 a, float2 b) {
    float diff = a.x - a.y;
    float wght1 = max(1.0 - 2.0 * d, 0.0);
    float wght2 = saturate((1.0 - d) + (min(a.x, b.x) + a.x > min(a.y, b.y) + a.y ? diff : -diff));
    return (wght1 * wght2) * (a.x * a.y);
}

float4 Strength(int2 p) {
    // grid   metric  pattern
    // A B    x y z   x y
    // D E F    o w   w z
    // G H I
    float4 A = Read(p + int2(-1, -1));
    float4 B = Read(p + int2(0, -1));
    float4 D = Read(p + int2(-1, 0));
    float4 E = Read(p);
    float4 F = Read(p + int2(1, 0));
    float4 G = Read(p + int2(-1, 1));
    float4 H = Read(p + int2(0, 1));
    float4 I = Read(p + int2(1, 1));

    return sqrt(float4(
        SfxStrength(D.z, float2(D.w, E.y), float2(A.w, D.y)),
        SfxStrength(F.x, float2(E.w, E.y), float2(B.w, F.y)),
        SfxStrength(H.z, float2(E.w, H.y), float2(H.w, I.y)),
        SfxStrength(H.x, float2(D.w, H.y), float2(G.w, G.y))));
}

float4 SfxSquared(int2 p) {
    float4 s = Read(p);
    return s * s;
}

// corner dominance at junctions
float4 SfxDominance(float3 x, float3 y, float3 z, float3 w) {
    return 2.0 * float4(x.y, y.y, z.y, w.y) - (float4(x.x, y.x, z.x, w.x) + float4(x.z, y.z, z.z, w.z));
}

// majority vote for ambiguous dominance junctions
float4 SfxVote(float4 d) {
    return (d > 0) && (((d.yzwx <= 0) && (d.wxyz <= 0)) || (d + d.zwxy > d.yzwx + d.wxyz));
}

// necessary but not sufficient junction condition for orthogonal edges
float SfxClear(float2 crn, float2 a, float2 b) {
    return (crn.x >= max(min(a.x, a.y), min(b.x, b.y))) && (crn.y >= max(min(a.x, b.y), min(b.x, a.y))) ? 1.0 : 0.0;
}

// Inject strength without creating new contradictions. The corner in question is x.
float SfxInject(float4 j, float4 s) {
    return j.x || (!j.y && !j.w && s.x > 0 && (j.z || s.x + s.z > s.y + s.w));
}

float4 Junctions(int2 p) {
    // grid   metric  pattern
    // A B C  x y z   x y
    // D E F    o w   w z
    // G H I

    // metric data
    float4 A = Other(p + int2(-1, -1));
    float4 B = Other(p + int2(0, -1));
    float4 D = Other(p + int2(-1, 0));
    float4 E = Other(p);
    float4 F = Other(p + int2(1, 0));
    float4 G = Other(p + int2(-1, 1));
    float4 H = Other(p + int2(0, 1));
    float4 I = Other(p + int2(1, 1));

    // strength data
    float4 As = SfxSquared(p + int2(-1, -1));
    float4 Bs = SfxSquared(p + int2(0, -1));
    float4 Cs = SfxSquared(p + int2(1, -1));
    float4 Ds = SfxSquared(p + int2(-1, 0));
    float4 Es = SfxSquared(p);
    float4 Fs = SfxSquared(p + int2(1, 0));
    float4 Gs = SfxSquared(p + int2(-1, 1));
    float4 Hs = SfxSquared(p + int2(0, 1));
    float4 Is = SfxSquared(p + int2(1, 1));

    // strength and dominance at the four junctions
    float4 jSx = float4(As.z, Bs.w, Es.x, Ds.y);
    float4 jSy = float4(Bs.z, Cs.w, Fs.x, Es.y);
    float4 jSz = float4(Es.z, Fs.w, Is.x, Hs.y);
    float4 jSw = float4(Ds.z, Es.w, Hs.x, Gs.y);
    float4 jx = SfxVote(SfxDominance(As.yzw, Bs.zwx, Es.wxy, Ds.xyz));
    float4 jy = SfxVote(SfxDominance(Bs.yzw, Cs.zwx, Fs.wxy, Es.xyz));
    float4 jz = SfxVote(SfxDominance(Es.yzw, Fs.zwx, Is.wxy, Hs.xyz));
    float4 jw = SfxVote(SfxDominance(Ds.yzw, Es.zwx, Hs.wxy, Gs.xyz));

    float4 res = float4(
        SfxInject(jx.zwxy, jSx.zwxy),
        SfxInject(jy.wxyz, jSy.wxyz),
        SfxInject(jz, jSz),
        SfxInject(jw.yzwx, jSw.yzwx));

    // single pixel and end of line detection
    res = min(res * (float4(jx.z, jy.w, jz.x, jw.y) + (1.0 - res.wxyz * res.yzwx)), 1.0);

    float4 cleared = float4(
        SfxClear(float2(D.z, E.x), float2(D.w, E.y), float2(A.w, D.y)),
        SfxClear(float2(F.x, E.z), float2(E.w, E.y), float2(B.w, F.y)),
        SfxClear(float2(H.z, I.x), float2(E.w, H.y), float2(H.w, I.y)),
        SfxClear(float2(H.x, G.z), float2(D.w, H.y), float2(G.w, G.y)));

    float4 h = float4(min(D.w, A.w), min(E.w, B.w), min(E.w, H.w), min(D.w, G.w));
    float4 v = float4(min(E.y, D.y), min(E.y, F.y), min(H.y, I.y), min(H.y, G.y));

    float4 orien = h + float4(D.w, E.w, E.w, D.w) > v + float4(E.y, E.y, H.y, H.y);  // orientation
    float4 hori  = float4(h < v) * cleared;  // horizontal edges
    float4 vert  = float4(h > v) * cleared;  // vertical edges

    return (res + 2.0 * hori + 4.0 * vert + 8.0 * orien) / 15.0;
}

uint4 SfxFlags(int2 p) {
    return (uint4)round(Read(p) * 15.0);
}

float4 Tags(int2 p) {
    // grid   corners  mids
    //   B    x   y      x
    // D E F           w   y
    //   H    w   z      z

    // read data
    uint4 E = SfxFlags(p);
    uint4 D = SfxFlags(p + int2(-1, 0)), D0 = SfxFlags(p + int2(-2, 0)), D1 = SfxFlags(p + int2(-3, 0));
    uint4 F = SfxFlags(p + int2(1, 0)), F0 = SfxFlags(p + int2(2, 0)), F1 = SfxFlags(p + int2(3, 0));
    uint4 B = SfxFlags(p + int2(0, -1)), B0 = SfxFlags(p + int2(0, -2)), B1 = SfxFlags(p + int2(0, -3));
    uint4 H = SfxFlags(p + int2(0, 1)), H0 = SfxFlags(p + int2(0, 2)), H1 = SfxFlags(p + int2(0, 3));

    // extract data
    bool4 Ec = (E & 1u) != 0, Eh = (E & 2u) != 0, Ev = (E & 4u) != 0, Eo = (E & 8u) != 0;
    bool4 Dc = (D & 1u) != 0, Dh = (D & 2u) != 0, Do = (D & 8u) != 0, D0c = (D0 & 1u) != 0, D0h = (D0 & 2u) != 0, D1h = (D1 & 2u) != 0;
    bool4 Fc = (F & 1u) != 0, Fh = (F & 2u) != 0, Fo = (F & 8u) != 0, F0c = (F0 & 1u) != 0, F0h = (F0 & 2u) != 0, F1h = (F1 & 2u) != 0;
    bool4 Bc = (B & 1u) != 0, Bv = (B & 4u) != 0, Bo = (B & 8u) != 0, B0c = (B0 & 1u) != 0, B0v = (B0 & 4u) != 0, B1v = (B1 & 4u) != 0;
    bool4 Hc = (H & 1u) != 0, Hv = (H & 4u) != 0, Ho = (H & 8u) != 0, H0c = (H0 & 1u) != 0, H0v = (H0 & 4u) != 0, H1v = (H1 & 4u) != 0;

    // Filter all corners.
    bool lvl1x = Ec.x, lvl1y = Ec.y, lvl1z = Ec.z, lvl1w = Ec.w;

    // lvl2 mid (left, right / up, down)
    bool2 lvl2x = bool2((Ec.x && Eh.y) && Dc.z, (Ec.y && Eh.x) && Fc.w);
    bool2 lvl2y = bool2((Ec.y && Ev.z) && Bc.w, (Ec.z && Ev.y) && Hc.x);
    bool2 lvl2z = bool2((Ec.w && Eh.z) && Dc.y, (Ec.z && Eh.w) && Fc.x);
    bool2 lvl2w = bool2((Ec.x && Ev.w) && Bc.z, (Ec.w && Ev.x) && Hc.y);

    // lvl3 corners (hori, vert)
    bool2 lvl3x = bool2(lvl2x.y && (Dh.y && Dh.x) && Fh.z, lvl2w.y && (Bv.w && Bv.x) && Hv.z);
    bool2 lvl3y = bool2(lvl2x.x && (Fh.x && Fh.y) && Dh.w, lvl2y.y && (Bv.z && Bv.y) && Hv.w);
    bool2 lvl3z = bool2(lvl2z.x && (Fh.w && Fh.z) && Dh.x, lvl2y.x && (Hv.y && Hv.z) && Bv.x);
    bool2 lvl3w = bool2(lvl2z.y && (Dh.z && Dh.w) && Fh.y, lvl2w.x && (Hv.x && Hv.w) && Bv.y);

    // lvl4 corners (hori, vert)
    bool2 lvl4x = bool2((Dc.x && Dh.y && Eh.x && Eh.y && Fh.x && Fh.y) && (D0c.z && D0h.w), (Bc.x && Bv.w && Ev.x && Ev.w && Hv.x && Hv.w) && (B0c.z && B0v.y));
    bool2 lvl4y = bool2((Fc.y && Fh.x && Eh.y && Eh.x && Dh.y && Dh.x) && (F0c.w && F0h.z), (Bc.y && Bv.z && Ev.y && Ev.z && Hv.y && Hv.z) && (B0c.w && B0v.x));
    bool2 lvl4z = bool2((Fc.z && Fh.w && Eh.z && Eh.w && Dh.z && Dh.w) && (F0c.x && F0h.y), (Hc.z && Hv.y && Ev.z && Ev.y && Bv.z && Bv.y) && (H0c.x && H0v.w));
    bool2 lvl4w = bool2((Dc.w && Dh.z && Eh.w && Eh.z && Fh.w && Fh.z) && (D0c.y && D0h.x), (Hc.w && Hv.x && Ev.w && Ev.x && Bv.w && Bv.x) && (H0c.y && H0v.z));

    // lvl5 mid (left, right / up, down)
    bool2 lvl5x = bool2(lvl4x.x && (F0h.x && F0h.y) && (D1h.z && D1h.w), lvl4y.x && (D0h.y && D0h.x) && (F1h.w && F1h.z));
    bool2 lvl5y = bool2(lvl4y.y && (H0v.y && H0v.z) && (B1v.w && B1v.x), lvl4z.y && (B0v.z && B0v.y) && (H1v.x && H1v.w));
    bool2 lvl5z = bool2(lvl4w.x && (F0h.w && F0h.z) && (D1h.y && D1h.x), lvl4z.x && (D0h.z && D0h.w) && (F1h.x && F1h.y));
    bool2 lvl5w = bool2(lvl4x.y && (H0v.x && H0v.w) && (B1v.z && B1v.y), lvl4w.y && (B0v.w && B0v.x) && (H1v.y && H1v.z));

    // lvl6 corners (hori, vert)
    bool2 lvl6x = bool2(lvl5x.y && (D1h.y && D1h.x), lvl5w.y && (B1v.w && B1v.x));
    bool2 lvl6y = bool2(lvl5x.x && (F1h.x && F1h.y), lvl5y.y && (B1v.z && B1v.y));
    bool2 lvl6z = bool2(lvl5z.x && (F1h.w && F1h.z), lvl5y.x && (H1v.y && H1v.z));
    bool2 lvl6w = bool2(lvl5z.y && (D1h.z && D1h.w), lvl5w.x && (H1v.x && H1v.w));

    // subpixels - 0 = E, 1 = D, 2 = D0, 3 = F, 4 = F0, 5 = B, 6 = B0, 7 = H, 8 = H0
    float4 crn;
    crn.x = (lvl1x && Eo.x || lvl3x.x && Eo.y || lvl4x.x && Do.x || lvl6x.x && Fo.y) ? 5.0 :
        (lvl1x || lvl3x.y && !Eo.w || lvl4x.y && !Bo.x || lvl6x.y && !Ho.w) ? 1.0 : lvl3x.x ? 3.0 : lvl3x.y ? 7.0 : lvl4x.x ? 2.0 : lvl4x.y ? 6.0 : lvl6x.x ? 4.0 : lvl6x.y ? 8.0 : 0.0;
    crn.y = (lvl1y && Eo.y || lvl3y.x && Eo.x || lvl4y.x && Fo.y || lvl6y.x && Do.x) ? 5.0 :
        (lvl1y || lvl3y.y && !Eo.z || lvl4y.y && !Bo.y || lvl6y.y && !Ho.z) ? 3.0 : lvl3y.x ? 1.0 : lvl3y.y ? 7.0 : lvl4y.x ? 4.0 : lvl4y.y ? 6.0 : lvl6y.x ? 2.0 : lvl6y.y ? 8.0 : 0.0;
    crn.z = (lvl1z && Eo.z || lvl3z.x && Eo.w || lvl4z.x && Fo.z || lvl6z.x && Do.w) ? 7.0 :
        (lvl1z || lvl3z.y && !Eo.y || lvl4z.y && !Ho.z || lvl6z.y && !Bo.y) ? 3.0 : lvl3z.x ? 1.0 : lvl3z.y ? 5.0 : lvl4z.x ? 4.0 : lvl4z.y ? 8.0 : lvl6z.x ? 2.0 : lvl6z.y ? 6.0 : 0.0;
    crn.w = (lvl1w && Eo.w || lvl3w.x && Eo.z || lvl4w.x && Do.w || lvl6w.x && Fo.z) ? 7.0 :
        (lvl1w || lvl3w.y && !Eo.x || lvl4w.y && !Ho.w || lvl6w.y && !Bo.x) ? 1.0 : lvl3w.x ? 3.0 : lvl3w.y ? 5.0 : lvl4w.x ? 2.0 : lvl4w.y ? 8.0 : lvl6w.x ? 4.0 : lvl6w.y ? 6.0 : 0.0;

    float4 mid;
    mid.x = (lvl2x.x &&  Eo.x || lvl2x.y &&  Eo.y || lvl5x.x &&  Do.x || lvl5x.y &&  Fo.y) ? 5.0 :
        lvl2x.x ? 1.0 : lvl2x.y ? 3.0 : lvl5x.x ? 2.0 : lvl5x.y ? 4.0 : (Ec.x && Dc.z && Ec.y && Fc.w) ? (Eo.x ? (Eo.y ? 5.0 : 3.0) : 1.0) : 0.0;
    mid.y = (lvl2y.x && !Eo.y || lvl2y.y && !Eo.z || lvl5y.x && !Bo.y || lvl5y.y && !Ho.z) ? 3.0 :
        lvl2y.x ? 5.0 : lvl2y.y ? 7.0 : lvl5y.x ? 6.0 : lvl5y.y ? 8.0 : (Ec.y && Bc.w && Ec.z && Hc.x) ? (!Eo.y ? (!Eo.z ? 3.0 : 7.0) : 5.0) : 0.0;
    mid.z = (lvl2z.x &&  Eo.w || lvl2z.y &&  Eo.z || lvl5z.x &&  Do.w || lvl5z.y &&  Fo.z) ? 7.0 :
        lvl2z.x ? 1.0 : lvl2z.y ? 3.0 : lvl5z.x ? 2.0 : lvl5z.y ? 4.0 : (Ec.z && Fc.x && Ec.w && Dc.y) ? (Eo.z ? (Eo.w ? 7.0 : 1.0) : 3.0) : 0.0;
    mid.w = (lvl2w.x && !Eo.x || lvl2w.y && !Eo.w || lvl5w.x && !Bo.x || lvl5w.y && !Ho.w) ? 1.0 :
        lvl2w.x ? 5.0 : lvl2w.y ? 7.0 : lvl5w.x ? 6.0 : lvl5w.y ? 8.0 : (Ec.w && Hc.y && Ec.x && Bc.z) ? (!Eo.w ? (!Eo.x ? 1.0 : 5.0) : 7.0) : 0.0;

    return (crn + 9.0 * mid) / 80.0;
}

float4 ScaleOutput(int2 p) {
    uint2 cell = (uint2)p / 3u;
    uint2 fp = (uint2)p - cell * 3u;
    uint4 tags = (uint4)round(Read(int2(cell)) * 80.0);
    uint4 mid = tags / 9u;
    uint4 crn = tags - 9u * mid;
    int sp;
    if (fp.y == 0) {
        sp = fp.x == 0 ? crn.x : (fp.x == 1 ? mid.x : crn.y);
    } else if (fp.y == 1) {
        sp = fp.x == 0 ? mid.w : (fp.x == 1 ? 0u : mid.y);
    } else {
        sp = fp.x == 0 ? crn.w : (fp.x == 1 ? mid.z : crn.z);
    }

    int2 offset = int2(0, 0);
    if (sp > 4)
        offset.y = sp > 6 ? sp - 6 : 4 - sp;
    else
        offset.x = sp > 2 ? sp - 2 : -sp;
    return Other(int2(cell) + offset);
}
)hlsl"
