// PianoGpuBench shaders: the 3D scene (instanced lit icospheres, per-pixel Blinn-Phong) and the cadence bar.
// Compiled into Contents/Resources/default.metallib when the build host has the Metal toolchain; always shipped as source too
// (Contents/Resources/PianoGpuBench.metal) for newLibraryWithSource: (--runtime-shaders, or no metallib in the bundle).
#include <metal_stdlib>
using namespace metal;

struct Vtx { float4 pos; float4 nrm; };

struct Uniforms {
    float4x4 viewProj;
    float4 camPos;
    float4 params;          // x time (s), y grid side, z spacing, w instance count
    float4 lightPos[8];     // xyz position, w intensity
    float4 lightColor[8];   // rgb colour, w attenuation
    uint4 counts;           // x light count
};

struct VOut {
    float4 position [[position]];
    float3 wpos;
    float3 nrm;
    float3 albedo;
};

static float3 hash_color(uint i)
{
    uint h = i * 2654435761u;
    h ^= h >> 13;
    return float3(float(h & 255u), float((h >> 8) & 255u), float((h >> 16) & 255u)) * (0.7 / 255.0) + 0.3;
}

vertex VOut scene_vs(uint vid [[vertex_id]], uint iid [[instance_id]],
                     device const Vtx *v [[buffer(0)]], constant Uniforms &u [[buffer(1)]])
{
    uint side = uint(u.params.y);
    float sp = u.params.z;
    float t = u.params.x;
    uint x = iid % side, y = (iid / side) % side, z = iid / (side * side);
    float3 center = (float3(float(x), float(y), float(z)) - float(side - 1) * 0.5) * sp;
    center.y += 0.4 * sin(t * 2.0 + float(iid) * 0.37);
    float a = t * (0.5 + float(iid % 7u) * 0.15);
    float ca = cos(a), sa = sin(a);
    float3x3 r = float3x3(float3(ca, 0.0, -sa), float3(0.0, 1.0, 0.0), float3(sa, 0.0, ca));
    float3 p = r * v[vid].pos.xyz;
    float3 n = r * v[vid].nrm.xyz;
    float3 w = center + p * 0.9;
    VOut o;
    o.position = u.viewProj * float4(w, 1.0);
    o.wpos = w;
    o.nrm = n;
    o.albedo = hash_color(iid);
    return o;
}

fragment float4 scene_fs(VOut in [[stage_in]], constant Uniforms &u [[buffer(1)]])
{
    float3 N = normalize(in.nrm);
    float3 V = normalize(u.camPos.xyz - in.wpos);
    float3 c = in.albedo * 0.08;
    uint nl = min(u.counts.x, 8u);
    for (uint i = 0; i < nl; i++) {
        float3 Lv = u.lightPos[i].xyz - in.wpos;
        float d2 = dot(Lv, Lv);
        float3 L = Lv * rsqrt(d2);
        float3 H = normalize(L + V);
        float diff = max(dot(N, L), 0.0);
        float spec = pow(max(dot(N, H), 0.0), 48.0);
        float att = u.lightPos[i].w / (1.0 + d2 * u.lightColor[i].w);
        c += (in.albedo * diff + spec) * u.lightColor[i].rgb * att;
    }
    return float4(c, 1.0);
}

struct BarU { float4 rect; float4 color; };   // rect: NDC x0, y0, x1, y1

vertex float4 bar_vs(uint vid [[vertex_id]], constant BarU &b [[buffer(0)]])
{
    float x = (vid & 1u) ? b.rect.z : b.rect.x;
    float y = (vid & 2u) ? b.rect.w : b.rect.y;
    return float4(x, y, 0.0, 1.0);
}

fragment float4 bar_fs(constant BarU &b [[buffer(0)]])
{
    return b.color;
}
