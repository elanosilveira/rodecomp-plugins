R"hlsl(
// xBRZ 3x. Distances use straight RGB at the shared opacity; hidden
// colours cannot introduce an edge or influence its direction.
float XbrDistance(float4 a, float4 b) {
    float3 d = a.rgb - b.rgb;
    float y = dot(d, float3(0.2627, 0.6780, 0.0593));
    float3 ycc = float3(y, (d.b - y) / 1.8814, (d.r - y) / 1.4746);
    return abs(a.a - b.a) + min(a.a, b.a) * length(ycc);
}

bool XbrNear(float4 a, float4 b) {
    return XbrDistance(a, b) < 30.0 / 255.0;
}

bool XbrSame(float4 a, float4 b) {
    return all(a == b) || (a.a == 0 && b.a == 0);
}

// Local axes point towards the two neighbours sharing this corner.
// Compare the cost of continuing their diagonal with the crossing one.
uint XbrStrength(int2 p, int2 u, int2 v, float4 c, float4 r, float4 b, float4 br) {
    if (XbrSame(c, r) || XbrSame(c, b)) return 0;
    float across = 4 * XbrDistance(r, b)
                 + XbrDistance(c, Read(p + u - v)) + XbrDistance(c, Read(p + v - u))
                 + XbrDistance(br, Read(p + 2*u)) + XbrDistance(br, Read(p + 2*v));
    float along = 4 * XbrDistance(c, br)
                + XbrDistance(r, Read(p - v)) + XbrDistance(b, Read(p - u))
                + XbrDistance(r, Read(p + 2*u + v)) + XbrDistance(b, Read(p + u + 2*v));
    if (across >= along) return 0;
    return 3.6 * across < along ? 2 : 1;
}

// Each byte stores a footprint (1 round, 2 diagonal, 3 shallow,
// 4 steep, 5 both) and bit 3 selects the second neighbour.
uint XbrShape(uint strength, uint sideU, uint sideV, float4 c,
              float4 r, float4 b, float4 br, float4 tr, float4 bl, float4 l, float4 t) {
    if (!strength) return 0;
    uint pick = XbrDistance(c, r) <= XbrDistance(c, b) ? 0 : 8;
    if (strength == 1) {
        bool overlap = (sideU && !XbrNear(c, bl)) || (sideV && !XbrNear(c, tr));
        bool bend = !XbrNear(c, br) && XbrNear(bl, b) && XbrNear(b, br)
                 && XbrNear(br, r) && XbrNear(r, tr);
        if (overlap || bend) return pick + 1;
    }
    float horizontal = XbrDistance(r, bl);
    float vertical = XbrDistance(b, tr);
    bool shallow = 2.2 * horizontal <= vertical && !XbrSame(c, bl) && !XbrSame(l, bl);
    bool steep = 2.2 * vertical <= horizontal && !XbrSame(c, tr) && !XbrSame(t, tr);
    return pick + 2 + (shallow ? 1 : 0) + (steep ? 2 : 0);
}

float4 XbrCorners(int2 p) {
    int2 x = int2(1, 0), y = int2(0, 1);
    float4 c = Read(p), r = Read(p+x), b = Read(p+y), l = Read(p-x), t = Read(p-y);
    float4 br = Read(p+x+y), tr = Read(p+x-y), tl = Read(p-x-y), bl = Read(p-x+y);
    uint se = XbrStrength(p, x, y, c, r, b, br);
    uint ne = XbrStrength(p, -y, x, c, t, r, tr);
    uint nw = XbrStrength(p, -x, -y, c, l, t, tl);
    uint sw = XbrStrength(p, y, -x, c, b, l, bl);
    return float4(XbrShape(se, ne, sw, c, r, b, br, tr, bl, l, t),
                  XbrShape(ne, nw, se, c, t, r, tr, tl, br, b, l),
                  XbrShape(nw, sw, ne, c, l, t, tl, bl, tr, r, b),
                  XbrShape(sw, se, nw, c, b, l, bl, br, tl, t, r)) / 255.0;
}

// q ranges from -1 to 1 around the centre of a rotated 3x3 block.
float XbrCoverage(uint shape, int2 q) {
    if (!shape) return 0;
    if (q.x == 1 && q.y == 1)
        return shape == 1 ? 0.45 : (shape == 2 ? 0.875 : 1.0);
    if (shape == 1) return 0;
    if (q.x + q.y == 1) {
        if (shape == 2) return 0.125;
        return shape == 5 || shape == (q.y == 1 ? 3 : 4) ? 0.75 : 0.25;
    }
    if (q.y == 1 && (shape == 3 || shape == 5)) return 0.25;
    if (q.x == 1 && (shape == 4 || shape == 5)) return 0.25;
    return 0;
}

float4 XbrOutput(int2 p) {
    int2 origin = p / 3;
    int2 q = p - 3 * origin - 1;
    float4 c = Read(origin);
    if (all(q == 0)) return c;
    uint4 flags = (uint4)round(Other(origin) * 255.0);
    if (!any(flags)) return c;
    float4 result = float4(c.rgb * c.a, c.a);
    int2 u = int2(1, 0), v = int2(0, 1);
    [unroll] for (int k = 0; k < 4; ++k) {
        float weight = XbrCoverage(flags[k] & 7, q);
        if (weight > 0) {
            float4 sampleColor = Read(origin + ((flags[k] & 8) ? v : u));
            sampleColor.rgb *= sampleColor.a;
            result = lerp(result, sampleColor, weight);
        }
        q = int2(-q.y, q.x);
        int2 next = -v;
        v = u;
        u = next;
    }
    if (result.a > 0) result.rgb /= result.a;
    return result;
}
)hlsl"