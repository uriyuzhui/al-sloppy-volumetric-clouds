// Benchmark-only billboard pass, compiled with the production flight shader.
// Instances are sorted back to front in view space. Positive z is forward.
struct PlumeVarying {
    float4 pos : SV_Position;
    float2 disk : TEXCOORD0;
    nointerpolation float3 material : TEXCOORD1; // forward depth, opacity, additive
};
PlumeVarying PlumeVS(float4 center : POSITION, float2 material : TEXCOORD0, uint id : SV_VertexID) {
    PlumeVarying v;
    float2 corner = float2(id&1, (id>>1)&1)*2-1;
    float2 q = center.xy + .5*center.w*corner;
    float z = center.z;
    v.pos = float4(q/float2(length(dx.xyz),length(dy.xyz)), dx.w*(dy.w-z)/(dy.w-dx.w), z);
    v.disk = corner;
    v.material = float3(z,material);
    return v;
}
float4 sprite(PlumeVarying v) {
    float m = saturate(1-dot(v.disk,v.disk));
    float a = m*m*v.material.y;
    clip(a-1./1024);
    return v.material.z>0 ? float4(a*float3(1,.68,.32),0) : float4(a*float3(.77,.75,.72),a);
}
float4 PlainPlume(PlumeVarying v) : SV_Target { return sprite(v); }
float4 DepthPlume(PlumeVarying v) : SV_Target {
    float4 fx = sprite(v);
    Raster r;
    r.pos = v.pos;
    r.uv = v.pos.xy / target.xy;
    // No terrain shadows: the endpoint is a particle, not a surface.
    marchWeather = 1;
    float4 front = VolumeTo(r,v.material.x).light;
    // C + T*(F + (1-a)*B) = (T*F + a*C) + (1-a)*(C + T*B).
    // With additive emission a=0. The same equation works for overlapping smoke.
    return float4((1-front.a)*fx.rgb + fx.a*front.rgb,fx.a);
}
