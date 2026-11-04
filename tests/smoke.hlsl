// Shaders for smoketest, compiled to DXIL at build time like the game's.

cbuffer Bones : register(b4) { float4 Bone[6]; }

float4 VS(float3 p : POSITION) : SV_Position { return float4(p.x + Bone[3].w, p.y, p.z, 1); }

// Samples in the order of RabbitFX's transparent shaders: normal map, lightmap, then
// diffuse. The registers are deliberately not in that order.
Texture2D Normal : register(t3);
Texture2D Lightmap : register(t4);
Texture2D Diffuse : register(t2);
SamplerState Point : register(s0);

float4 PS(float4 position : SV_Position) : SV_Target {
    const float2 uv = float2(0.5, 0.5);
    float4 n = Normal.Sample(Point, uv);
    float4 l = Lightmap.Sample(Point, uv);
    return Diffuse.Sample(Point, uv) * saturate(1 + n.x * l.y * 1e-9);
}
