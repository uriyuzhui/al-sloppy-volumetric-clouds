// Four by four light and opacity samples on each billboard at its own depth.
// This amortizes the ray integral across pixels, without quantizing distance.
struct Tile {
    float4 pos : SV_Position;
    float3 ray : TEXCOORD0;
};
float2 tileOrigin(uint i) { return float2(i%64,i/64)*4; }
Tile TileVS(float4 center : POSITION, uint id : SV_VertexID, uint i : SV_InstanceID) {
    Tile t;
    float2 uv = float2(id&1,(id>>1)&1);
    float2 xy = tileOrigin(i)+4*uv;
    t.pos = float4(xy/256*float2(2,-2)+float2(-1,1),0,1);
    // Centers at 0.5 and 3.5 correspond to the billboard's outer edges.
    float2 q = center.xy + center.w*(uv-.5)*(4./3.);
    t.ray = float3(.5 + float2(.5,-.5)*q/(center.z*float2(length(dx.xyz),length(dy.xyz))),center.z);
    return t;
}
float4 BakeTile(Tile t) : SV_Target {
    marchWeather = 1;
    Raster r;
    r.uv = saturate(t.ray.xy);
    r.pos = float4(r.uv*target.xy,0,1);
    return VolumeTo(r,t.ray.z).light;
}
struct CachedSprite {
    PlumeVarying v;
    float2 uv : TEXCOORD2;
};
CachedSprite CachedVS(float4 center : POSITION, float2 material : TEXCOORD0, uint id : SV_VertexID, uint i : SV_InstanceID) {
    CachedSprite o;
    o.v = PlumeVS(center,material,id);
    o.uv = (tileOrigin(i)+2+1.5*o.v.disk)/256;
    return o;
}
Texture2D<float4> frontTile : register(t30);
float4 CachedPlume(CachedSprite s) : SV_Target {
    float4 fx = sprite(s.v);
    float4 front = frontTile.SampleLevel(wrapLinear,s.uv,0);
    return float4((1-front.a)*fx.rgb + fx.a*front.rgb,fx.a);
}
