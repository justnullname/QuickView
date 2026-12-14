// QuickView v7.0 - GPU Straight-to-Premultiplied Alpha Upload Pass
// Runs a single fullscreen triangle over a transient immutable straight-alpha
// BGRA8/RGBA8 texture and writes premultiplied RGB + preserved A into a
// persistent shader-resource render target.

Texture2D<float4> t_src : register(t0);

struct VSOut {
    float4 pos : SV_Position;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? -3.0f : 1.0f);
    o.pos = float4(p, 0.0f, 1.0f);
    return o;
}

float4 PSMain(VSOut inp) : SV_Target {
    float4 c = t_src.Load(int3(int2(inp.pos.xy), 0));
    return float4(c.rgb * c.a, c.a);
}
