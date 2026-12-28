// All distances are metres in a rotating, body-centred coordinate system.
cbuffer Frame : register(b0) {
    float4 eye, dx, dy, look, sun, layer, style, options, effects, target;
    float4 oldEye, oldDx, oldDy, oldLook, temporal, orbit, foregroundFX;
    float4 lightEast, lightNorth, lightUp, lightInfo; // tangent-radial lighting volume
    float4 horizonSettings; // maximum opacity loss, sky band weight, scattering enabled, low-altitude depth scale
    float4 replayShells; // configured low, middle, high shell altitudes (m)
    // Pairs of smoothstep edges in metres per pixel. See Profile.OrbitKeys.
    float4 orbitMip30, orbitMip84Light30, orbitLight84Relief, orbitShadow;
    float4 cumulusNoise; // xy cumulus frequency and width, zw global width and frequency scales
    float4 jitter; // xy current and zw previous projection offset in NDC
};
Texture3D<float4> field : register(t0);
Texture2D<float> depth : register(t1);
Texture2DMS<float> depthMS : register(t2);
Texture2D<float4> cloud : register(t3);
Texture2D<float4> info : register(t4);
Texture2D<float4> history : register(t5);
Texture2D<float4> ranges : register(t6);
Texture2D<float4> sunMap : register(t7);
Texture2D<float4> weatherA : register(t8);
Texture2D<float4> weatherB : register(t9);
Texture2D<float4> fxOnWhite : register(t16);
Texture2D<float4> exhaust : register(t11);
Texture3D<float4> lightVolume : register(t17);
Texture2D<float2> blueNoise : register(t20);
SamplerState wrapLinear : register(s0);

struct Raster { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
Raster Triangle(uint id : SV_VertexID) {
    Raster r;
    r.uv = float2((id<<1)&2, id&2);
    r.pos = float4(r.uv*float2(2,-2)+float2(-1,1),0,1);
    return r;
}

float sceneZ(int2 pixel) {
    float z;
    [branch] if (target.z > 1) z = depthMS.Load(pixel,0);
    else z = depth.Load(int3(pixel,0));
    return z > 0 ? dx.w / (z + (1-z)*dx.w/dy.w) : 1e9;
}

float3 rayAt(float2 uv) {
    // The D3D11 multisampled landscape pass uses an intermediate color
    // target with inverted Y. Flip only the camera ray, never scene depth.
    // Local flight and single-sample scaled cameras retain their own basis.
    if (look.w==2 && target.z>1) uv.y=1-uv.y;
    return normalize(look.xyz + (2*uv.x-1+jitter.x)*dx.xyz + (1-2*uv.y+jitter.y)*dy.xyz);
}

// Closest approach formulation remains usable in scaled space.
float2 crossings(float3 p, float3 d, float radius) {
    float along = -dot(p,d);
    float3 mid = p + d*along;
    float disc = radius*radius - dot(mid,mid);
    float halfChord = sqrt(max(0,disc));
    return disc > 0 ? along + float2(-halfChord,halfChord) : float2(1e10,-1e10);
}

// Scale cloud detail, never weather coordinates or the placement of storm cells.
// Unconfigured frames from older callers have all four components zero.
float cloudFrequency() { return cumulusNoise.x>0 ? cumulusNoise.w : 1; }
float cloudWidth() { return cumulusNoise.x>0 ? cumulusNoise.z : 1; }
float cloudRamp(float lo, float hi, float value) {
    float scale=cloudWidth();
    float expand=.5*(hi-lo)*(scale-1);
    return lo-expand < hi+expand ? smoothstep(lo-expand,hi+expand,value) : step(.5*(lo+hi),value);
}

float4 noise3(float3 p) { return field.SampleLevel(wrapLinear,p,0); }

float3 curlFront(float3 n,float3 axis,float strength) {
    float angle = strength*exp(-max(0,1-dot(axis,n))*48);
    float s,c;
    sincos(angle,s,c);
    return n*c + cross(axis,n)*s + axis*(dot(n,axis)*(1-c));
}

// Keep synoptic systems larger than individual clouds on Earth-sized bodies.
float weatherScale() { return style.x * sqrt(max(1,eye.w/1000000)); }

float3 frontsAt(float3 n,float phase) {
    float3 shear = noise3(n*1.85).abr-.5;
    n = normalize(n+shear*.052);
    float pulse = sin(phase);
    n = curlFront(n,normalize(float3(.38,.56,.74)),3.4+1.2*pulse);
    n = curlFront(n,normalize(float3(-.75,-.49,.44)),-3.1+1.3*pulse);
    n = curlFront(n,normalize(float3(.53,-.56,-.63)),-3.2-1.1*cos(phase));
    n = curlFront(n,normalize(float3(-.47,.56,-.72)),3.3-.97*cos(phase));
    return n;
}

float3 fronts(float3 n) { return frontsAt(n,style.z); }

// h=0 and h=1 are reference levels. Include the entire elevated
// moisture layer in the ray bounds even with deep convection disabled.
float ceiling() { return max(layer.y+.46*(layer.y-layer.x),options.w); }
float iceHeight() { return max(ceiling()+200,layer.y+3600*style.x); }
float shellHeight() { return (ceiling()-layer.x)/(layer.y-layer.x); }

// Coverage, inversion strength, relative condensation height and upper moisture. Sample in
// the wind frame so features travel with their parent weather systems.
float4 weatherAt(float3 n,float3 curled,float phase) {
    float3 q = curled * (eye.w/(550000*weatherScale()));
    float3 cycle = float3(sin(phase),cos(phase),sin(2*phase));
    float4 warp = noise3(q + .052*cycle);
    float3 f = q + (warp.abr-.5)*.15;
    float4 front = noise3(f + .27 + .043*cycle);
    float4 pockets = noise3(f*4.7 - .117*cycle);
    // A wandering tropical convergence zone, drier subtropical air
    // and two broad storm tracks. Use the uncurled latitude so a
    // cyclone cannot wrap a whole climate belt around its centre.
    float latitude = abs(n.y + .19*(warp.a-.5) + .022*cycle.x);
    float tropical = 1-smoothstep(.025,.22,latitude);
    float dry = smoothstep(.15,.41,latitude)*(1-smoothstep(.49,.69,latitude));
    float track = smoothstep(.51,.74,latitude)*(1-smoothstep(.83,.97,latitude));
    float belts = -.052 + .035*tropical - .083*dry + .129*track;
    belts += .056*(warp.r-.5) - .059*smoothstep(.89,1,abs(n.y));
    float cover = saturate(layer.z + (front.b-.5)*1.23 + (pockets.a-.5)*.44 + belts);
    float stable = smoothstep(.34,.68,.65*front.a+.35*pockets.b+.10*abs(n.y)+.08*dry-.009*tropical);
    // Synthetic surface parcel. The profile base sets the reference
    // dew-point depression, roughly 8 kelvin per kilometre of lift.
    float temp = 300-42*latitude*latitude+9*(front.r-.5);
    float spread = layer.x*.008 + 11*(.49-cover) + 13*(pockets.b-.5)
                 - 13*stable*smoothstep(.66,.97,cover);
    float dew = temp-clamp(spread,-4,35);
    // Bolton LCL temperature, dry adiabatic pressure ratio and
    // hypsometric thickness using mean parcel temperature.
    float tlcl = 56+rcp(rcp(dew-56)+log(temp/dew)/800);
    float logPressureRatio = 3.5*log(temp/tlcl);
    float base = 14.63*(temp+tlcl)*logPressureRatio;
    float offset = (base-layer.x)/(layer.y-layer.x);
    // A separate moist intrusion above the inversion can remain
    // saturated over dry low air. Its phase differs from surface weather.
    float upper = .58*front.g+.42*pockets.r+.11*track+.22*(layer.z-.45);
    return float4(cover,stable,offset,upper);
}

#ifdef ASVC_EARTH
// Set to 1 to restore the extra precipitating sheet over overlapping decks.
// The original replay precipitation remains available to SampleAtmosphere.
#define ASVC_RAIN_SHIELD 0

// These axes are geographic directions expressed in the same moving
// coordinate frame as the ray. They apply only to global conditions.
cbuffer Geography : register(b2) {
    float4 longitudeZero, northPole, longitudeEast; // .w: replayMode, stormCount, 1/replayH
    float4 stormCore[8];      // xyz = geo unit center, w = peak wind (m/s)
    float4 stormAxis[8];      // xyz = shear tangent axis, w = eye radius (km)
    float4 replayTime;        // x = blend, y = dtSeconds, z = hasAux+2*hasFlow, w = 1/blendLoH
    float4 replayAdvect;      // x = bakeTimeMod, y = liveTimeMod, z = orbitDeltaT (+900/-900/0), w = orbitAlpha
    float4 flightRotLow[3];   // body-space 3x3 inverse low-wind rotation ([0].w = active)
    float4 flightRotMid[3];   // body-space 3x3 inverse mid-wind rotation
    float4 flightDelta;       // xyz = per-frame body-space low-cloud shift (m), w = |xyz|
};
Texture2D<float4> orbitalDetail : register(t10);
Texture2D<float4> layers0 : register(t12);
Texture2D<float4> state0 : register(t13);
Texture2D<float4> layers1 : register(t14);
Texture2D<float4> state1 : register(t15);
Texture2D<float4> replaySem : register(t18);   // R=closed, G=open, B=streets, A=convMid
Texture2D<float4> replayVert : register(t19);  // R=lowBase/3km, G=lowTop/4.5km, B=conn, A=cirrus
Texture2D<float4> replaySem1 : register(t21);  // ASVR v2 slot B semantics
Texture2D<float4> replayVert1 : register(t22); // ASVR v2 slot B vertical
Texture2D<float4> replayAux0 : register(t23);  // ASVR v2 slot A: u_high, v_high, surf_rh, sqrt(rain)
Texture2D<float4> replayAux1 : register(t24);  // ASVR v2 slot B aux
Texture2D<float4> replayFlow0 : register(t25); // ASVR v2 forward DIS flow k0->k1: dxL, dyL, dxH, dyH (+-8 px on 360x180)

#ifdef ASVC_REPLAY
bool isReplay() { return true; }
// The renderer chooses the March entry point once per draw. Other
// passes keep using the live weather flag. Both values are uniform.
static int marchWeather = 0;
bool hasWeather() { return marchWeather==0 ? temporal.w>0 : marchWeather>0; }
#else
bool isReplay() { return false; }
bool hasWeather() { return temporal.w>0; }
#endif

float3 geographic(float3 n) {
    return float3(dot(n,longitudeZero.xyz),dot(n,northPole.xyz),dot(n,longitudeEast.xyz));
}

float2 geoUV(float3 n) {
    float edge = .5/max(1,temporal.w);
    float lon = dot(n.xz,n.xz)<1e-12 ? 0 : atan2(n.z,n.x);
    return float2(.5+lon/6.28318530718,clamp(.5-asin(clamp(n.y,-1,1))/3.14159265,edge,1-edge));
}

float3 advectSphere(float3 gn, float2 uvMs, float dtSec) {
    float3 gE = cross(gn, float3(0, 1, 0));
    float eLen = length(gE);
    gE = eLen > 1e-4 ? gE / eLen : float3(0, 0, 1);
    float3 gN = cross(gE, gn);
    // Clamp max displacement so polar/extreme wind steps stay smooth on the sphere
    float2 disp = clamp(uvMs * dtSec, -480000.0, 480000.0) / 6371000.0;
    return normalize(gn + gE * disp.x + gN * disp.y);
}

float3 flightAdvectLow(float3 v) {
    return float3(dot(v, flightRotLow[0].xyz), dot(v, flightRotLow[1].xyz), dot(v, flightRotLow[2].xyz));
}
float3 flightUnadvectLow(float3 v) {
    return flightRotLow[0].xyz * v.x + flightRotLow[1].xyz * v.y + flightRotLow[2].xyz * v.z;
}
float3 flightAdvectMid(float3 v) {
    return float3(dot(v, flightRotMid[0].xyz), dot(v, flightRotMid[1].xyz), dot(v, flightRotMid[2].xyz));
}

#ifdef ASVC_REPLAY
float2 geoUVEdge(float3 n, float edge) {
    float lon = dot(n.xz, n.xz) < 1e-12 ? 0 : atan2(n.z, n.x);
    return float2(.5 + lon / 6.28318530718, clamp(.5 - asin(clamp(n.y, -1, 1)) / 3.14159265, edge, 1.0 - edge));
}

float3 uvToGeo(float2 uv) {
    float lon = (uv.x - .5) * 6.28318530718;
    float lat = (.5 - uv.y) * 3.14159265359;
    float cl = cos(lat);
    return float3(cl * cos(lon), sin(lat), cl * sin(lon));
}

// Smooth log-odds blend reduces double-exposure greying between sparse keyframes.
float3 blendOccupancy(float3 a, float3 b, float t) {
    float3 ac = clamp(a, .004, .996);
    float3 bc = clamp(b, .004, .996);
    float3 la = log(ac / (1.0 - ac));
    float3 lb = log(bc / (1.0 - bc));
    float3 lo = rcp(1.0 + exp(-lerp(la, lb, t)));
    return saturate(lerp(lerp(a, b, t), lo, .55));
}

struct BlendOut {
    float4 a : SV_Target0;
    float4 b : SV_Target1;
};

struct BlendLoOut {
    float4 a : SV_Target0;
    float4 b : SV_Target1;
    float4 c : SV_Target2;
    float2 moisture : SV_Target3; // live only, humidity and normalized precipitation
};

BlendOut BlendReplayHi(Raster r) {
    float3 gn = uvToGeo(r.uv);
    float edgeHi = .5 * max(1e-4, longitudeEast.w);
    float edgeLo = .5 * max(1e-4, replayTime.w);
    float2 uvLo = float2(r.uv.x, clamp(r.uv.y, edgeLo, 1.0 - edgeLo));
    float t = replayTime.x;
    float dt = replayTime.y;
    bool hasAux = fmod(replayTime.z, 2.0) > .5;
    bool hasFlow = replayTime.z >= 1.5;
    float2 uv0L, uv1L, uv0M, uv1M, uv0H, uv1H;
    [branch] if (hasFlow) {
        float4 fl = replayFlow0.SampleLevel(wrapLinear, uvLo, 0);
        float2 dL = ((fl.rg - .5) * 16.0) / float2(360.0, 180.0);
        float2 dH = ((fl.ba - .5) * 16.0) / float2(360.0, 180.0);
        float2 dM = lerp(dL, dH, .55);
        uv0L = float2(r.uv.x - dL.x * t, clamp(r.uv.y - dL.y * t, edgeHi, 1.0 - edgeHi));
        uv1L = float2(r.uv.x + dL.x * (1.0 - t), clamp(r.uv.y + dL.y * (1.0 - t), edgeHi, 1.0 - edgeHi));
        uv0M = float2(r.uv.x - dM.x * t, clamp(r.uv.y - dM.y * t, edgeHi, 1.0 - edgeHi));
        uv1M = float2(r.uv.x + dM.x * (1.0 - t), clamp(r.uv.y + dM.y * (1.0 - t), edgeHi, 1.0 - edgeHi));
        uv0H = float2(r.uv.x - dH.x * t, clamp(r.uv.y - dH.y * t, edgeHi, 1.0 - edgeHi));
        uv1H = float2(r.uv.x + dH.x * (1.0 - t), clamp(r.uv.y + dH.y * (1.0 - t), edgeHi, 1.0 - edgeHi));
    } else {
        float4 s0 = state0.SampleLevel(wrapLinear, uvLo, 0);
        float4 s1 = state1.SampleLevel(wrapLinear, uvLo, 0);
        float2 wLow = (lerp(s0.ba, s1.ba, t) - .5) * 64.0;
        float4 x0 = hasAux ? replayAux0.SampleLevel(wrapLinear, uvLo, 0) : float4(.5,.5,.6,0);
        float4 x1 = hasAux ? replayAux1.SampleLevel(wrapLinear, uvLo, 0) : float4(.5,.5,.6,0);
        float2 wHigh = hasAux ? (lerp(x0.rg, x1.rg, t) - .5) * 100.0 : wLow * 1.45;
        float2 wMid = lerp(wLow, wHigh, .55);
        uv0L = geoUVEdge(advectSphere(gn, -wLow,  dt * t), edgeHi);
        uv1L = geoUVEdge(advectSphere(gn,  wLow,  dt * (1.0 - t)), edgeHi);
        uv0M = geoUVEdge(advectSphere(gn, -wMid,  dt * t), edgeHi);
        uv1M = geoUVEdge(advectSphere(gn,  wMid,  dt * (1.0 - t)), edgeHi);
        uv0H = geoUVEdge(advectSphere(gn, -wHigh, dt * t), edgeHi);
        uv1H = geoUVEdge(advectSphere(gn,  wHigh, dt * (1.0 - t)), edgeHi);
    }
    float4 l0L = layers0.SampleLevel(wrapLinear, uv0L, 0);
    float4 l1L = layers1.SampleLevel(wrapLinear, uv1L, 0);
    float4 l0M = layers0.SampleLevel(wrapLinear, uv0M, 0);
    float4 l1M = layers1.SampleLevel(wrapLinear, uv1M, 0);
    float4 l0H = layers0.SampleLevel(wrapLinear, uv0H, 0);
    float4 l1H = layers1.SampleLevel(wrapLinear, uv1H, 0);
    float3 cov = blendOccupancy(float3(l0L.r, l0M.g, l0H.b), float3(l1L.r, l1M.g, l1H.b), t);
    float lwp = sqrt(lerp(l0L.a * l0L.a, l1L.a * l1L.a, t));
    float4 semL = lerp(replaySem.SampleLevel(wrapLinear, uv0L, 0), replaySem1.SampleLevel(wrapLinear, uv1L, 0), t);
    float  semC = lerp(replaySem.SampleLevel(wrapLinear, uv0M, 0).a, replaySem1.SampleLevel(wrapLinear, uv1M, 0).a, t);
    BlendOut o;
    o.a = float4(cov, lwp);
    o.b = float4(semL.rgb, semC);
    return o;
}

BlendLoOut BlendReplayLo(Raster r) {
    float3 gn = uvToGeo(r.uv);
    float edgeLo = .5 * max(1e-4, replayTime.w);
    float2 uvLo = float2(r.uv.x, clamp(r.uv.y, edgeLo, 1.0 - edgeLo));
    float t = replayTime.x;
    float dt = max(1.0, replayTime.y);
    bool hasAux = fmod(replayTime.z, 2.0) > .5;
    bool hasFlow = replayTime.z >= 1.5;
    float4 s0 = state0.SampleLevel(wrapLinear, uvLo, 0);
    float4 s1 = state1.SampleLevel(wrapLinear, uvLo, 0);
    float2 wLow = (lerp(s0.ba, s1.ba, t) - .5) * 64.0;
    float4 x0 = hasAux ? replayAux0.SampleLevel(wrapLinear, uvLo, 0) : float4(.5,.5,.6,0);
    float4 x1 = hasAux ? replayAux1.SampleLevel(wrapLinear, uvLo, 0) : float4(.5,.5,.6,0);
    float2 wHigh = hasAux ? (lerp(x0.rg, x1.rg, t) - .5) * 100.0 : wLow * 1.45;
    float2 velL = wLow;
    float2 velH = wHigh;
    float2 uv0L, uv1L, uv0H, uv1H;
    [branch] if (hasFlow) {
        float4 fl = replayFlow0.SampleLevel(wrapLinear, uvLo, 0);
        float2 dL = ((fl.rg - .5) * 16.0) / float2(360.0, 180.0);
        float2 dH = ((fl.ba - .5) * 16.0) / float2(360.0, 180.0);
        uv0L = float2(r.uv.x - dL.x * t, clamp(r.uv.y - dL.y * t, edgeLo, 1.0 - edgeLo));
        uv1L = float2(r.uv.x + dL.x * (1.0 - t), clamp(r.uv.y + dL.y * (1.0 - t), edgeLo, 1.0 - edgeLo));
        uv0H = float2(r.uv.x - dH.x * t, clamp(r.uv.y - dH.y * t, edgeLo, 1.0 - edgeLo));
        uv1H = float2(r.uv.x + dH.x * (1.0 - t), clamp(r.uv.y + dH.y * (1.0 - t), edgeLo, 1.0 - edgeLo));
        float cosLat = max(.12, sqrt(max(0.0, 1.0 - gn.y * gn.y)));
        float2 flowL = float2(dL.x * 360.0 * 111195.0 * cosLat / dt, -dL.y * 180.0 * 111195.0 / dt);
        float2 flowH = float2(dH.x * 360.0 * 111195.0 * cosLat / dt, -dH.y * 180.0 * 111195.0 / dt);
        // Blend envelope optical flow with parcel wind so clouds stream physically inside slow decks
        velL = lerp(flowL, wLow, .60);
        velH = lerp(flowH, wHigh, .55);
        // Near tracked cyclone cores, keep translational advection locked to storm track (rotation adds spin!)
        int nS = min(3, (int)(northPole.w + .5));
        float coreMask = 0.0;
        [loop] for (int s = 0; s < nS; s++) {
            float rKm = length(gn - stormCore[s].xyz) * 6371.0;
            coreMask = max(coreMask, smoothstep(550.0, 220.0, rKm) * smoothstep(14.0, 30.0, stormCore[s].w));
        }
        velL = lerp(velL, flowL, coreMask);
        velH = lerp(velH, flowH, coreMask * .75);
    } else {
        uv0L = geoUVEdge(advectSphere(gn, -wLow,  dt * t), edgeLo);
        uv1L = geoUVEdge(advectSphere(gn,  wLow,  dt * (1.0 - t)), edgeLo);
        uv0H = geoUVEdge(advectSphere(gn, -wHigh, dt * t), edgeLo);
        uv1H = geoUVEdge(advectSphere(gn,  wHigh, dt * (1.0 - t)), edgeLo);
    }
    float4 st0 = state0.SampleLevel(wrapLinear, uv0L, 0);
    float4 st1 = state1.SampleLevel(wrapLinear, uv1L, 0);
    float4 v0L = replayVert.SampleLevel(wrapLinear, uv0L, 0);
    float4 v1L = replayVert1.SampleLevel(wrapLinear, uv1L, 0);
    float  v0H = replayVert.SampleLevel(wrapLinear, uv0H, 0).a;
    float  v1H = replayVert1.SampleLevel(wrapLinear, uv1H, 0).a;
    BlendLoOut o;
    o.a = lerp(st0, st1, t);
    o.b = float4(lerp(v0L.rgb, v1L.rgb, t), lerp(v0H, v1H, t));
    o.c = float4(saturate(velL / 64.0 + .5), saturate(velH / 120.0 + .5));
#if ASVC_RAIN_SHIELD
    float2 rainA = replayAux0.SampleLevel(wrapLinear,uv0L,0).ba;
    float2 rainB = replayAux1.SampleLevel(wrapLinear,uv1L,0).ba;
    o.moisture = hasAux ? lerp(float2(rainA.x,rainA.y*rainA.y),
                               float2(rainB.x,rainB.y*rainB.y),t) : 0;
#else
    o.moisture = 0;
#endif
    return o;
}
#endif

// RGBA8 maps store layer fractions, sqrt(liquid), sqrt(ice), sqrt(energy)
// and two wind components. Decode the nonlinear channels before blending.
void earthSample(float3 n,float blend,out float4 layers,out float4 state) {
    float2 uv = geoUV(n);
    float4 a = layers0.SampleLevel(wrapLinear,uv,0);
    float4 c = state0.SampleLevel(wrapLinear,uv,0);
    a.a *= a.a;
    c.xy *= c.xy;
#ifdef ASVC_REPLAY
    layers = a;
    state = c;
#else
    float4 b = layers1.SampleLevel(wrapLinear,uv,0);
    float4 d = state1.SampleLevel(wrapLinear,uv,0);
    b.a *= b.a;
    d.xy *= d.xy;
    layers = lerp(a,b,blend);
    state = lerp(c,d,blend);
#endif
}

// Exact orthonormal 3x3 rotations for incommensurate aperiodic 3D spherical sampling.
// Prevents any repeating grid/tile patterns across the entire Earth at any zoom level.
float3 rotA(float3 p) {
    return mul(float3x3(.80,-.48,.36, .60,.64,-.48, 0.0,.60,.80), p);
}
float3 rotB(float3 p) {
    return mul(float3x3(.36,.80,-.48, -.48,.60,.64, .80,0.0,.60), p);
}
float3 rotC(float3 p) {
    return mul(float3x3(-.48,.36,.80, .64,-.48,.60, .60,.80,0.0), p);
}

// Seamless 100% aperiodic 3D hash, smooth exact-wavelength value noise, and 8-cell Voronoi gap.
// Used during the one-time 8192x4096 BakeWeather pass (ZERO periodicity anywhere on Earth, ZERO runtime cost!).
float3 hash33(float3 p) {
    p = frac(p * float3(.1031, .1030, .0973));
    p += dot(p, p.yxz + 33.33);
    return frac((p.xxy + p.yxx) * p.zyx);
}

float3 vnoise3(float3 p) {
    float3 i = floor(p);
    float3 f = p - i;
    f = f * f * (3.0 - 2.0 * f);
    float3 n000 = hash33(i);
    float3 n100 = hash33(i + float3(1, 0, 0));
    float3 n010 = hash33(i + float3(0, 1, 0));
    float3 n110 = hash33(i + float3(1, 1, 0));
    float3 n001 = hash33(i + float3(0, 0, 1));
    float3 n101 = hash33(i + float3(1, 0, 1));
    float3 n011 = hash33(i + float3(0, 1, 1));
    float3 n111 = hash33(i + float3(1, 1, 1));
    return lerp(lerp(lerp(n000, n100, f.x), lerp(n010, n110, f.x), f.y),
                lerp(lerp(n001, n101, f.x), lerp(n011, n111, f.x), f.y), f.z);
}

// Returns (F1 = distance to nearest cell center, F2-F1 = distance to Voronoi edge).
float2 worleyCell3(float3 p) {
    float3 base = floor(p - .5), f = p - base;
    float d1 = 8.0, d2 = 8.0;
    [loop] for (int k = 0; k < 8; k++) {
        float3 g = float3(k & 1, (k >> 1) & 1, (k >> 2) & 1);
        float3 r = g + .14 + .72 * hash33(base + g) - f;
        float d = dot(r, r);
        if (d < d1) { d2 = d1; d1 = d; }
        else if (d < d2) { d2 = d; }
    }
    float s1 = sqrt(d1);
    return float2(s1, sqrt(d2) - s1);
}

// Rodrigues rotation of vector v around unit axis k by angle a (radians).
float3 rotAxis(float3 v, float3 k, float a) {
    float s, c;
    sincos(a, s, c);
    return v * c + cross(k, v) * s + k * (dot(k, v) * (1.0 - c));
}

// The flight mask pass can bind two 256-square windows of the full atlas
// side by side. Origins are mip-aligned global texels, one per hemisphere.
float2 atlasWindow(float2 uv, float pole, bool local) {
    if (!local) return uv;
    float2 origin = pole>0 ? oldEye.xy : oldEye.zw;
    return (uv*float2(8192,4096)-origin)*float2(1./512,1./256)+float2(pole>0 ? 0 : .5,0);
}
float4 sampleDualLambert(Texture2D<float4> tex, float3 gn, float mip, bool local) {
    float pole = gn.y >= 0 ? 1.0 : -1.0;
    float2 uv0 = float2(.5 - .25 * pole, .5) + gn.xz * float2(.23, .46) * rsqrt(max(1e-5, 1.0 + pole * gn.y));
    float4 w = tex.SampleLevel(wrapLinear, atlasWindow(uv0,pole,local), mip);
    [branch] if (abs(gn.y) < .05) {
        float2 uv1 = float2(.5 + .25 * pole, .5) + gn.xz * float2(.23, .46) * rsqrt(max(1e-5, 1.0 - pole * gn.y));
        w = lerp(tex.SampleLevel(wrapLinear, atlasWindow(uv1,-pole,local), mip), w, smoothstep(-.05, .05, abs(gn.y)));
    }
    return w;
}
float4 sampleDualLambert(Texture2D<float4> tex, float3 gn, float mip) {
    return sampleDualLambert(tex,gn,mip,false);
}

float2 replayLayerVel(float3 gn, int layerIdx) {
    float4 vt = replayFlow0.SampleLevel(wrapLinear, geoUV(gn), 0);
    float2 vL = (vt.rg - .5) * 64.0;
    float2 vH = (vt.ba - .5) * 120.0;
    return layerIdx == 0 ? vL : (layerIdx == 1 ? lerp(vL, vH, .55) : vH);
}

// Sample the hardware-mipmapped dual Lambert equal-area 3-layer replay atlas.
// For dynamic ASVR v2 (replayAdvect.z != 0), warps atlas A (and B when ready) along per-layer
// velocity so clouds glide continuously at 60 FPS across and between 15-min epochs!
// Warp uses true epoch alpha (replayAdvect.w) while blend uses smoothed orbit.y (alpha * nxtMix).
float4 replayAtlasRaw(float3 gn, float footprint, int layerIdx, bool local) {
    float mip = clamp(log2(max(1.0, footprint * 500.0 * max(.25, orbit.w) / eye.w)), 0.0, 5.0 + log2(max(1.0, orbit.w)));
    float dt = abs(replayAdvect.z);
    float alpha = replayAdvect.w;
    float mixB = orbit.y;
    bool isDyn = dt > .5;
    float2 vLayer = isDyn ? replayLayerVel(gn, layerIdx) : 0;
    float3 gnA = isDyn ? advectSphere(gn, -vLayer, dt * alpha) : gn;
    float4 a = sampleDualLambert(weatherA, gnA, mip, local);
    [branch] if (replayAdvect.z > .5 && mixB > 1e-4) {
        float4 b = sampleDualLambert(weatherB, advectSphere(gn, vLayer, dt * (1.0 - alpha)), mip, local);
        a = lerp(a, b, mixB);
    }
    return a;
}
float4 replayAtlasRaw(float3 gn, float footprint, int layerIdx) {
    return replayAtlasRaw(gn,footprint,layerIdx,false);
}

// Regional visible cover proxy. Suppress the faint optical tails of
// adjacent banks before a local square root can amplify them. A regional
// average is not a measured sky fraction, especially for translucent ice.
float layerPresence(float opacity) {
    return smoothstep(.055, .11, opacity);
}
float visibleCover(float opacity) {
    return saturate(opacity * layerPresence(opacity) * 1.35);
}
float regionMask(float3 gn, int level) {
    float4 m = replayAtlasRaw(gn, 12000, level);
    return level==0 ? m.r : level==1 ? m.g : m.b;
}

// A world-space patch of the two 12 km regional masks. Sample both
// advected epochs once per texel, retaining the full lookup beyond the rim.
Texture2D<float2> nearbyMasks : register(t26);
void patchBasis(out float3 up, out float3 east, out float3 north) {
    up=normalize(eye.xyz);
    east=normalize(cross(up,abs(up.y)<.98 ? float3(0,1,0) : float3(1,0,0)));
    north=cross(east,up);
}
float2 RegionalMasks(Raster r) : SV_Target {
    float3 up,east,north;
    patchBasis(up,east,north);
    float2 xy=(r.uv-.5)*replayShells.w;
    float3 dir=up*sqrt(saturate(1-dot(xy,xy)))+xy.x*east+xy.y*north;
    float3 gn=geographic(dir);
    bool local = orbit.z<0;
    return float2(replayAtlasRaw(gn,12000,0,local).r,replayAtlasRaw(gn,12000,1,local).g);
}
float2 flightMasks(float3 n, float3 gn) {
    [branch] if (replayShells.w>0) {
        float3 up,east,north;
        patchBasis(up,east,north);
        float2 uv=float2(dot(n,east),dot(n,north))/replayShells.w;
        [branch] if (dot(n,up)>0 && max(abs(uv.x),abs(uv.y))<.498)
            return nearbyMasks.SampleLevel(wrapLinear,uv+.5,0);
    }
    return float2(regionMask(gn,0),regionMask(gn,1));
}

float4 replayAtlasRaw(float3 gn, float footprint) {
    return replayAtlasRaw(gn, footprint, 0);
}

// Bounded (<950 km) aperiodic 3D km offset per half-cycle so Phase 0 and Phase 1
// never collide or snap back to t=0 every Tp/2.
float3 replayCycleOffset(float id) {
    return float3(frac(id * .38196601) * 913.0,
                  frac(id * .61803399) * 877.0,
                  frac(id * .75487767) * 941.0);
}

// Enhance the atlas with crisp aperiodic sub-texel cumulus puffs & edges below 4.0 km/px.
// In dynamic ASVR v2, advects the micro-detail with a variance-preserving dual-phase wind cycle!
float4 replaySampleLEO(float3 gn, float footprint, int layerIdx) {
    float4 atl = replayAtlasRaw(gn, footprint, layerIdx);
    float microW = 1.0 - smoothstep(220.0, 4000.0, footprint);
    [branch] if (microW > .01 && max(atl.r, max(atl.g, atl.b)) > .005) {
        float3 pKm = gn * 6371.0;
        // Keep the neutral fine-band bias without sampling the old 13 km octave.
        float subW = 1.0 - smoothstep(300.0, 980.0, footprint);
        bool isDyn = abs(replayAdvect.z) > .5;
        float2 vLay = isDyn ? replayLayerVel(gn, layerIdx) : 0;
        const float TpLEO = 7200.0;
        float4 m0 = .5, m1 = .5, m2 = .5;
        [loop] for (int ph = 0; ph < 2; ph++) {
            float tw = ph == 1 ? 1.0 : 0.0;
            float3 pCurKm = pKm;
            if (isDyn) {
                float uCur = fmod(replayAdvect.y + (ph == 0 ? 0.0 : .5 * TpLEO), 86400.0) / TpLEO;
                float idxCur = floor(uCur);
                float pCur = frac(uCur);
                tw = sin(3.14159265 * pCur);
                pCurKm = advectSphere(gn, -vLay, (pCur - .5) * TpLEO) * 6371.0 + replayCycleOffset(idxCur * 2.0 + (float)ph);
            }
            if (tw > .005) {
                float3 bend = (noise3(rotA(pCurKm*cloudFrequency()) * (1.0 / 240.0)).abr - .5) * 18.0;
                float4 a0 = noise3(rotA(pCurKm*cloudFrequency()) * (1.0 / 260.0));
                float4 a1 = field.SampleLevel(wrapLinear, rotB(pCurKm*cloudFrequency() + bend) * (1.0 / 84.0),
                    smoothstep(orbitMip84Light30.x, orbitMip84Light30.y, footprint));
                float4 a2 = field.SampleLevel(wrapLinear, rotC(pCurKm*cloudFrequency() + bend * .50) * (1.0 / 30.0) + .14 * (a1.abr - .5),
                    smoothstep(orbitMip30.x, orbitMip30.y, footprint) +
                    smoothstep(orbitMip30.z, orbitMip30.w, footprint));
                m0 += tw * (a0 - .5);
                m1 += tw * (a1 - .5);
                m2 += tw * (a2 - .5);
            }
        }

        float puff = .44 * (m1.r - .49) + .42 * (m2.r - .49) + .36 * (.5 - .49) * subW;
        float wisp = .44 * (m1.a - .49) + .38 * (m2.a - .49) + .26 * (.5 - .49) * subW;
        float envR = atl.r * (1.0 - atl.r) * 2.60 + .22 * smoothstep(.04, .28, atl.r) * (1.0 - atl.r);
        float envG = atl.g * (1.0 - atl.g) * 2.35 + .20 * smoothstep(.04, .28, atl.g) * (1.0 - atl.g);
        float envB = atl.b * (1.0 - atl.b) * 1.55 + .14 * smoothstep(.04, .24, atl.b) * (1.0 - atl.b);
        float rNew = saturate(atl.r + microW * puff * envR * 2.50);
        float gNew = saturate(atl.g + microW * (.66 * puff + .34 * wisp) * envG * 2.18);
        float bNew = saturate(atl.b + microW * wisp * envB * 1.45);
        // Clean cumulus & frontal boundaries (NO pinhole carving or cobweb cracks!)
        float sharpW = microW * .72 * smoothstep(.05, .36, atl.a + .14 * max(atl.r, atl.g));
        atl.r = lerp(rNew, smoothstep(.09, .86, rNew), sharpW);
        atl.g = lerp(gNew, smoothstep(.09, .86, gNew), sharpW);
        atl.b = bNew;
        // Multi-scale overcast relief hierarchy (Worley .g strictly in HEIGHT, never alpha!):
        // Strictly guard 30 km Worley domes OUT of High cirrus & Hurricane CDO canopies so Irma/Jose/Arctic
        // stay silky smooth while Low/Mid overcast plains get unclipped 260/84/30 km multi-scale relief!
        float cloudPresence = smoothstep(.05, .28, max(atl.r, max(atl.g, atl.b)));
        float scGuard = smoothstep(.52, .14, atl.b);
        float fineMask = smoothstep(.34, .06, atl.b);
        float macroSwell = .22 * (m0.r - .48) + .12 * (m0.b - .48);
        float scaleMix = smoothstep(.18, .82, m0.g);
        float broadDome = (m1.g - .48) * .54 * scGuard;
        float fineDome = (m2.g - .48) * .38 * scGuard + (.5 - .48) * .12 * subW * fineMask;
        float dome = macroSwell + lerp(broadDome, fineDome, scaleMix) + .18 * (m2.g - .48) * scGuard;
        float rawInt = m0.a * .54 + m1.r * .46;
        float clusterW = lerp(.20, 1.44, smoothstep(.22, .80, rawInt)) + .60 * pow(saturate(m0.a * .45 + m1.r * .55), 2.5);
        float thickFloor = smoothstep(.38, .88, atl.a);
        float baseScale = lerp(1.0, lerp(.82, lerp(.86, .58, scGuard), thickFloor), microW * cloudPresence);
        float reliefGain = clusterW * cloudPresence * (.52 + .48 * smoothstep(.05, .52, atl.a));
        atl.a = saturate(atl.a * baseScale + microW * (macroSwell * .34 * cloudPresence + dome * reliefGain * (.25 + .75 * scGuard)));
    }
    return atl;
}

float4 replaySampleLEO(float3 gn, float footprint) {
    return replaySampleLEO(gn, footprint, 0);
}

// Smooth heightfield evaluator strictly for normal maps & sunward shadows:
// Matched 260/84/30 km multi-scale relief with strict High/CDO silkiness guard -> ZERO drywall stucco!
float replaySmoothHeight(float3 gn, float foot, float4 chW, int layerIdx) {
    float4 s = replayAtlasRaw(gn, max(foot, 950.0), layerIdx);
    float h = dot(s, chW);
    float microW = 1.0 - smoothstep(220.0, 3200.0, foot);
    float cloudPresence = smoothstep(.05, .28, max(s.r, max(s.g, s.b)));
    if (microW > .02 && cloudPresence > .02) {
        float3 pKm = gn * 6371.0;
        // Keep the neutral fine-band bias without sampling the old 13 km octave.
        float subW = 1.0 - smoothstep(240.0, 850.0, foot);
        float isLowMid = 1.0 - step(.05, chW.z);
        float scGuard = smoothstep(.52, .14, s.b) * isLowMid;
        float fineMask = smoothstep(.34, .06, s.b) * isLowMid;
        bool isDyn = abs(replayAdvect.z) > .5;
        float2 vLay = isDyn ? replayLayerVel(gn, layerIdx) : 0;
        const float TpLEO = 7200.0;
        float midW = 1.0 - smoothstep(orbitLight84Relief.z, orbitLight84Relief.w, foot);
        float4 m0 = .5, m1 = .5, m2 = .5;
        [loop] for (int ph = 0; ph < 2; ph++) {
            float tw = ph == 1 ? 1.0 : 0.0;
            float3 pCurKm = pKm;
            if (isDyn) {
                float uCur = fmod(replayAdvect.y + (ph == 0 ? 0.0 : .5 * TpLEO), 86400.0) / TpLEO;
                float idxCur = floor(uCur);
                float pCur = frac(uCur);
                tw = sin(3.14159265 * pCur);
                pCurKm = advectSphere(gn, -vLay, (pCur - .5) * TpLEO) * 6371.0 + replayCycleOffset(idxCur * 2.0 + (float)ph);
            }
            if (tw > .005) {
                float4 a0 = noise3(rotA(pCurKm*cloudFrequency()) * (1.0 / 260.0));
                float4 a1 = field.SampleLevel(wrapLinear, rotB(pCurKm*cloudFrequency()) * (1.0 / 84.0),
                    smoothstep(orbitLight84Relief.x, orbitLight84Relief.y, foot));
                float4 a2 = .5;
                [branch] if (midW > .005) {
                    a2 = lerp(.5, field.SampleLevel(wrapLinear, rotC(pCurKm*cloudFrequency()) * (1.0 / 30.0) + .12 * (a1.abr - .5),
                        smoothstep(orbitMip84Light30.z, orbitMip84Light30.w, foot)), midW);
                }
                m0 += tw * (a0 - .5);
                m1 += tw * (a1 - .5);
                m2 += tw * (a2 - .5);
            }
        }
        float macroSwell = .22 * (m0.r - .48) + .12 * (m0.b - .48);
        float scaleMix = smoothstep(.18, .82, m0.g);
        float broadDome = (m1.g - .48) * .54 * scGuard;
        float fineDome = (m2.g - .48) * .38 * scGuard + (.5 - .48) * .12 * subW * fineMask;
        float dome = macroSwell + lerp(broadDome, fineDome, scaleMix) + .18 * (m2.g - .48) * scGuard;
        float rawInt = m0.a * .54 + m1.r * .46;
        float clusterW = lerp(.20, 1.44, smoothstep(.22, .80, rawInt)) + .60 * pow(saturate(m0.a * .45 + m1.r * .55), 2.5);
        float thickFloor = smoothstep(.38, .88, s.a);
        float baseScale = lerp(1.0, lerp(.82, lerp(.86, .58, scGuard), thickFloor), microW * cloudPresence);
        float reliefGain = clusterW * cloudPresence * (.52 + .48 * smoothstep(.05, .52, s.a));
        h = saturate(h * baseScale + microW * (macroSwell * .34 * cloudPresence + dome * reliefGain * (.25 + .75 * scGuard)));
    }
    return h;
}

// 11-tap Nyquist-safe variable-length & dual-scale curved streamline LIC (ZERO lever-arm rings!)
// Never multiplies pKm (6371 km) by a spatially varying frequency; instead blends fixed-frequency
// fine (crossKm) & broad (crossKm * 2.15) streaks by widthMix, while lenMod varies streak length
// via Gaussian kernel decay -> long-tail short dashes to 350 km jet ribbons, 100% artifact-free!
float flowStreak3(float3 pKm, float3 dir, float3 crossDir, float crossKm, float lenMod, float widthMix, float curveKm, float3 bend) {
    float accS = 0, accL = 0, wSum = 0;
    float stepS = crossKm * .38;
    float crossL = crossKm * 2.05;
    float stepL = crossL * .38;
    float crossF = max(5.2, crossKm * .45);
    float stepF = crossF * .38;
    float invS = 1.0 / crossKm;
    float invL = 1.0 / crossL;
    float invF = 1.0 / crossF;
    float sigma = max(.85, 2.35 * lenMod);
    [loop] for (int t = -5; t <= 5; t++) {
        float ft = (float)t;
        float w = exp(-pow(abs(ft) / sigma, 1.65));
        float3 ptS = pKm + dir * (ft * stepS) + crossDir * (ft * ft * curveKm) + bend;
        float3 ptL = pKm + dir * (ft * stepL) + crossDir * (ft * ft * curveKm * 1.4) + bend;
        float3 ptF = pKm + dir * (ft * stepF) + crossDir * (ft * ft * curveKm * .22) + bend;
        float sS = vnoise3(rotB(ptS) * invS).x - .5;
        float sL = vnoise3(rotA(ptL) * invL + float3(6.1, 13.7, 2.9)).z - .5;
        float fRaw = vnoise3(rotC(ptF) * invF + float3(17.3, 4.9, 11.7)).y;
        float sF = ((1.0 - 2.0 * abs(fRaw - .5)) - .704) * 1.45;
        accS += w * (sS + .54 * sF);
        accL += w * (sL + .36 * sS);
        wSum += w;
    }
    return lerp(accS, accL, widthMix) / max(.6, sqrt(wSum) * 1.04);
}

// Compute swirled geo coord & cyclone tangent vectors at a given advection time offset tau (s).
void replayStormSwirl(float3 gn, float tau, out float3 gnSwirl, out float3 stormTang, out float3 stormOutTang,
                      out float stormNear, out float stormTangW, out float stormOutW) {
    gnSwirl = gn;
    stormTang = float3(0, 0, 0);
    stormOutTang = float3(0, 0, 0);
    stormNear = 0; stormTangW = 0; stormOutW = 0;
    int nS = min(3, (int)(northPole.w + .5));
    [loop] for (int s = 0; s < nS; s++) {
        float3 sc = stormCore[s].xyz;
        float3 d3 = gn - sc;
        float rKm = length(d3) * 6371.0;
        const float SWIRL_OUTER = 1180.0;
        if (rKm < SWIRL_OUTER) {
            float peak = stormCore[s].w;
            float eyeR = max(11.0, stormAxis[s].w);
            float hemi = sc.y >= 0 ? 1.0 : -1.0;
            float swirlCut = smoothstep(SWIRL_OUTER, SWIRL_OUTER * .30, rKm);
            float intensity = smoothstep(12.0, 44.0, peak);
            float swirlRad = 185.0 + peak * 2.8;
            float spinRate = intensity * 0.000095 * exp(-rKm / 340.0) * swirlCut;
            float swirlAng = hemi * ((1.35 + 2.35 * intensity) * exp(-rKm / swirlRad)
                           * smoothstep(eyeR * .25, eyeR * 1.7, rKm) * swirlCut - spinRate * tau);
            float3 dRot = rotAxis(d3, sc, swirlAng);
            gnSwirl = normalize(sc + dRot);
            stormNear = max(stormNear, (1.0 - smoothstep(45.0, 210.0, rKm)) * intensity);
            float3 rad = normalize(d3 - sc * dot(d3, sc) + float3(1e-5, 0, 0));
            float3 tang = normalize(cross(sc, rad) * hemi - rad * .36);
            float3 outT = normalize(cross(sc, rad) * (-hemi * smoothstep(eyeR * 2.5, eyeR * 8.0, rKm)) + rad * .72);
            float tw = exp(-pow(rKm / (260.0 + peak * 4.2), 1.38))
                     * smoothstep(eyeR * .5, eyeR * 1.7, rKm) * swirlCut * (.40 + .60 * intensity);
            float ow = exp(-pow(rKm / (360.0 + peak * 5.2), 1.30))
                     * smoothstep(eyeR * 1.8, eyeR * 5.5, rKm) * swirlCut * (.45 + .55 * intensity);
            stormTang += tang * tw;
            stormOutTang += outT * ow;
            stormTangW = max(stormTangW, tw);
            stormOutW = max(stormOutW, ow);
        }
    }
}

struct ReplayOct {
    float3 n0, n1, n2, n3, n4, n5, n6, n7;
    float fHuge, fMeso, fCell, fPuff, fFine, ridgeConv, lenMod, widthMix, bMacro, burstRelief;
};

ReplayOct evalReplayOctaves(float3 pSw) {
    pSw *= cloudFrequency();
    ReplayOct o;
    o.n0 = vnoise3(rotA(pSw) * (1.0 / 620.0));
    o.n1 = vnoise3(rotB(pSw) * (1.0 / 270.0) + .35 * (o.n0 - .5) + float3(3.1,7.4,2.8));
    o.n2 = vnoise3(rotC(pSw) * (1.0 / 122.0) + .32 * (o.n1.yzx - .5) + float3(8.2,1.9,5.3));
    o.n3 = vnoise3(rotA(pSw) * (1.0 / 55.0)  + .28 * (o.n2.zxy - .5) + float3(2.7,9.3,6.1));
    o.n4 = vnoise3(rotB(pSw) * (1.0 / 25.5)  + .24 * (o.n3.yzx - .5) + float3(6.4,3.7,9.5));
    o.n5 = vnoise3(rotC(pSw) * (1.0 / 13.0)  + .20 * (o.n4.zxy - .5) + float3(1.5,8.6,4.2));
    o.n6 = vnoise3(rotA(pSw) * (1.0 / 7.0)   + .18 * (o.n5.yzx - .5) + float3(4.8,2.1,7.9));
    o.n7 = vnoise3(rotB(pSw) * (1.0 / 4.0)   + .15 * (o.n6.zxy - .5) + float3(9.1,5.2,1.4));
    o.lenMod   = clamp(exp(.85 * (o.n0.y - .5) + .75 * (o.n1.x - .5)), .42, 2.25);
    o.widthMix = saturate(.50 + 1.25 * (o.n0.z - .5) + .95 * (o.n1.z - .5));
    o.bMacro   = smoothstep(.28, .82, o.n1.y * .55 + o.n2.x * .45);
    float bMeso   = pow(saturate(o.n2.y * .55 + o.n3.x * .45 + .15 * (o.n1.y - .5)), 2.2);
    float bTower  = pow(saturate(o.n3.z * .50 + o.n4.y * .50), 3.0);
    float bTurret = pow(saturate(o.n5.y * .55 + o.n6.z * .45), 2.8);
    o.burstRelief = saturate(.42 * o.bMacro * bMeso + .72 * bTower * (.35 + .65 * o.bMacro) + .45 * bTurret * bTower);
    o.fHuge = (o.n0.x - .5) * 1.30 + (o.n1.z - .5) * 1.10;
    o.fMeso = (o.n1.x - .5) * .90  + (o.n2.x - .5) * 1.20 + (o.n2.z - .5) * .45;
    o.fCell = (o.n3.x - .5) * 1.30 + (o.n3.y - .5) * .65;
    o.fPuff = (o.n4.x - .5) * 1.05 + (o.n4.y - .5) * .60 + (o.n5.y - .5) * .62 + (o.n6.x - .5) * .42 + (o.n7.x - .5) * .22;
    o.fFine = (o.n5.x - .5) * .78  + (o.n6.y - .5) * .62 + (o.n7.y - .5) * .34;
    o.ridgeConv = 1.0 - abs(2.0 * o.n4.y - 1.0);
    return o;
}

void evalReplayLowDetail(float3 pSw, float3 pKm, ReplayOct oc, float3 windDir, float3 crossDir,
                         float windAni, float stormTangW, float polarW, float w0, float w1, float w2, float w3,
                         float layLowR, float vertLowG,
                         out float closedZ, out float crownClosed, out float closedCarve,
                         out float openZ, out float crownOpen,
                         out float cumulusZ, out float crownCumulus,
                         out float streetsZ, out float crownStreets,
                         out float polarStratus, out float crownPolar, out float polarRibbon) {
    closedZ = .65 * oc.fMeso + .55 * oc.fCell + .42 * oc.fPuff;
    crownClosed = .32 + .24 * oc.fMeso + .35 * oc.burstRelief;
    closedCarve = 0;
    [branch] if (w0 > .03 && layLowR > .03) {
        float3 pwC = pSw + (oc.n1 - .5) * 68.0 + (oc.n2 - .5) * 44.0 + (oc.n3.yzx - .5) * 22.0 + (oc.n4 - .5) * 11.0;
        float2 cSmall = worleyCell3(rotA(pwC) * (1.0 / 19.0));
        float2 cLarge = worleyCell3(rotB(pwC) * (1.0 / 44.0) + float3(5.3, 1.9, 7.1));
        float sizeMix = saturate(.38 + 1.25 * (oc.n1.z - .5) + .85 * (oc.n0.x - .5) + .32 * vertLowG);
        float f1  = lerp(cSmall.x, cLarge.x, sizeMix);
        float pancake = smoothstep(.84, .12, f1 + .20 * (oc.n4.z - .5) + .14 * (oc.n5.x - .5));
        float cellRim = smoothstep(.20, .02, lerp(cSmall.y, cLarge.y, sizeMix) + .06 * (oc.n4.x - .5)) * (.45 + .55 * oc.n5.z);
        float deckWave = saturate(.48 + .95 * oc.fMeso + .52 * oc.fCell);
        float leadField = .55 * oc.fMeso + .62 * oc.fCell + .42 * oc.fPuff + .48 * (pancake - .5);
        float leadBreak = smoothstep(-.08, -.52, leadField) * smoothstep(.22, .72, 1.0 - deckWave);
        closedZ = .74 * (pancake - .38) - .32 * cellRim + .70 * oc.fMeso + .50 * oc.fCell + .52 * oc.fPuff + .38 * oc.fFine - 1.55 * leadBreak;
        crownClosed = saturate(.08 + .82 * pancake * (.55 + .45 * deckWave) + .22 * saturate(.5 + oc.fPuff + .45 * oc.fFine) + .16 * pancake * oc.burstRelief - .36 * cellRim);
        closedCarve = w0 * saturate(leadBreak * 1.15 + .14 * cellRim * (1.0 - .55 * deckWave));
    }

    openZ = .60 * oc.fCell + .58 * oc.fPuff;
    crownOpen = .35 + .40 * oc.burstRelief;
    [branch] if (w1 > .03 && layLowR > .03) {
        float3 pwO = pSw + (oc.n0 - .5) * 90.0 + (oc.n1.yzx - .5) * 86.0 + (oc.n2 - .5) * 52.0 + (oc.n3 - .5) * 28.0 + (oc.n4.zxy - .5) * 14.0;
        float2 o1 = worleyCell3(rotB(pwO) * (1.0 / 42.0) + float3(2.7, 9.1, 4.3));
        float2 o2 = worleyCell3(rotC(pwO) * (1.0 / 88.0) + float3(8.4, 3.2, 1.6));
        float go = lerp(o1.y, o2.y, saturate(.46 + 1.20 * (oc.n1.y - .5) + .80 * (oc.n0.y - .5)));
        float wall = smoothstep(.22, .025, go + .11 * (oc.n4.x - .5) + .06 * (oc.n5.y - .5));
        float popcorn = smoothstep(.30, .76, oc.n4.y * .32 + oc.n5.y * .32 + oc.n6.x * .22 + oc.n7.x * .14);
        float arcBreak = smoothstep(.26, .74, .48 + .92 * oc.fMeso + .62 * oc.fCell + .45 * (oc.n3.z - .5));
        float beadWall = wall * (.10 + 1.38 * popcorn) * (.15 + 1.08 * arcBreak);
        float strayPop = smoothstep(.54, .84, oc.n4.x * .28 + oc.n5.x * .36 + oc.n6.y * .22 + oc.n7.y * .14) * .85;
        openZ = 2.65 * max(beadWall, strayPop * .62) - 1.26 + .48 * oc.fMeso + .52 * oc.fPuff + .38 * oc.fFine;
        crownOpen = saturate(.10 + .54 * max(beadWall, strayPop * .55) + .40 * max(beadWall, strayPop * .55) * oc.burstRelief);
    }

    float cuStreak = 0;
    [branch] if (w2 > .05 && layLowR > .03) {
        cuStreak = flowStreak3(pKm, windDir, crossDir, 15.0, oc.lenMod * .80, oc.widthMix, (oc.n1.y - .5) * 1.2, (oc.n2 - .5) * 32.0);
    }
    float cuArc = 1.0 - abs(2.0 * oc.n2.y - 1.0);
    float cuCluster = .78 * oc.fMeso + .68 * (cuArc - .48) + .90 * oc.fCell + (.45 * lerp(.35, 1.0, windAni) * smoothstep(.10, .42, layLowR)) * cuStreak;
    float bankShape = .68 * (oc.n4.x - .48) + .48 * (oc.n4.y - .48) + .42 * (oc.n5.y - .48) + .30 * (oc.n6.x - .5) + .16 * (oc.n7.x - .5);
    cumulusZ = cuCluster + .86 * bankShape;
    crownCumulus = saturate(.22 + .34 * saturate(.5 + .55 * oc.fCell + .45 * oc.fPuff + .30 * oc.fFine) + .42 * oc.burstRelief * smoothstep(-.15, .50, cumulusZ));

    float rolls = 0;
    [branch] if (w3 > .04 && layLowR > .03) {
        rolls = flowStreak3(pKm, windDir, crossDir, 13.5, oc.lenMod * 1.15, oc.widthMix, (oc.n1.z - .5) * 1.0, (oc.n2 - .5) * 26.0) * lerp(.45, 1.0, windAni);
    }
    streetsZ = 1.75 * rolls + .55 * oc.fMeso + .50 * bankShape;
    crownStreets = saturate(.20 + .34 * saturate(.5 + .60 * rolls + .40 * oc.fPuff + .25 * oc.fFine) + .40 * oc.burstRelief * saturate(.5 + rolls));

    polarStratus = 0; polarRibbon = 0;
    [branch] if (polarW > .02 && layLowR > .02) {
        polarRibbon = flowStreak3(pKm, windDir, crossDir, 15.0, oc.lenMod * .95, oc.widthMix, (oc.n1.y - .5) * 1.4, (oc.n1 - .5) * 52.0 + (oc.n3 - .5) * 16.0);
        float polarRibW = lerp(.55, 1.48, max(windAni, stormTangW) * smoothstep(.12, .45, layLowR));
        polarStratus = polarRibW * polarRibbon + .22 * oc.fHuge + .68 * oc.fMeso + .62 * oc.fCell + .58 * oc.fPuff + .44 * oc.fFine;
    }
    crownPolar = saturate(.22 + .36 * saturate(.5 + .45 * oc.fCell + .40 * oc.fPuff + .30 * oc.fFine + .25 * polarRibbon) * (.62 + .38 * oc.bMacro) + .30 * oc.burstRelief);
}

// Rich, 100% aperiodic, long-tail multifractal 3-layer global cloud generator.
// For dynamic ASVR v2 (replayAdvect.z != 0), advects each layer's procedural noise with a
// variance-preserving dual-phase cycle matching replayAtlasRaw()'s display velocity!
float4 bakeReplayAtlas(float3 gn) {
    float3 pKm = gn * 6371.0;
    bool dyn = abs(replayAdvect.z) > .5;
    float tBake = replayAdvect.x;

    // Layer advection velocities (m/s) from BlendReplayLo SV_Target2 (t25)
    float2 vL = 0, vH = 0, vM = 0;
    if (dyn) {
        float4 vt = replayFlow0.SampleLevel(wrapLinear, geoUV(gn), 0);
        vL = (vt.rg - .5) * 64.0;
        vH = (vt.ba - .5) * 120.0;
        vM = lerp(vL, vH, .55);
    }

    // Dual-phase variance-preserving weights (sin^2 + cos^2 == 1) with aperiodic per-cycle offsets
    // so Phase 0 and Phase 1 never collide or snap back to t=0 every Tp/2. Exact divisors of 86400s.
    const float Tp = 14400.0, TpH = 10800.0;
    float p0 = 0.0, p1 = 0.5, tau0 = 0.0, tau1 = 0.0, phW0 = 0.0, phW1 = 1.0;
    float pH0 = 0.0, pH1 = 0.5, tauH0 = 0.0, tauH1 = 0.0, phHW0 = 0.0, phHW1 = 1.0;
    float3 off0 = 0, off1 = 0, offH0 = 0, offH1 = 0;
    if (dyn) {
        float u0 = fmod(tBake, 86400.0) / Tp;
        float u1 = fmod(tBake + .5 * Tp, 86400.0) / Tp;
        float idx0 = floor(u0), idx1 = floor(u1);
        p0 = frac(u0); p1 = frac(u1);
        tau0 = (p0 - .5) * Tp; tau1 = (p1 - .5) * Tp;
        phW0 = sin(3.14159265 * p0); phW1 = sin(3.14159265 * p1);
        off0 = replayCycleOffset(idx0 * 2.0);
        off1 = replayCycleOffset(idx1 * 2.0 + 1.0);

        float uH0 = fmod(tBake, 86400.0) / TpH;
        float uH1 = fmod(tBake + .5 * TpH, 86400.0) / TpH;
        float idxH0 = floor(uH0), idxH1 = floor(uH1);
        pH0 = frac(uH0); pH1 = frac(uH1);
        tauH0 = (pH0 - .5) * TpH; tauH1 = (pH1 - .5) * TpH;
        phHW0 = sin(3.14159265 * pH0); phHW1 = sin(3.14159265 * pH1);
        offH0 = replayCycleOffset(idxH0 * 2.0 + 17.0);
        offH1 = replayCycleOffset(idxH1 * 2.0 + 18.0);
    }

    float3 gnL0 = (dyn && phW0 > .005) ? advectSphere(gn, -vL, tau0) : gn;
    float3 gnL1 = (dyn && phW1 > .005) ? advectSphere(gn, -vL, tau1) : gn;
    float3 gnM0 = (dyn && phW0 > .005) ? advectSphere(gn, -vM, tau0) : gn;
    float3 gnM1 = (dyn && phW1 > .005) ? advectSphere(gn, -vM, tau1) : gn;
    float3 gnH0 = (dyn && phHW0 > .005) ? advectSphere(gn, -vH, tauH0) : gn;
    float3 gnH1 = (dyn && phHW1 > .005) ? advectSphere(gn, -vH, tauH1) : gn;

    // Step 1: Unadvected storm geometry for ERA5 anchoring & wind alignment
    float3 gnSwirl, stormTang, stormOutTang;
    float stormNear, stormTangW, stormOutW;
    replayStormSwirl(gn, 0.0, gnSwirl, stormTang, stormOutTang, stormNear, stormTangW, stormOutW);
    float3 pSw = gnSwirl * 6371.0;
    ReplayOct oc0 = evalReplayOctaves(pSw);

    float3 n0 = oc0.n0, n1 = oc0.n1, n2 = oc0.n2, n3 = oc0.n3, n4 = oc0.n4, n5 = oc0.n5, n6 = oc0.n6, n7 = oc0.n7;
    float lenMod = oc0.lenMod, widthMix = oc0.widthMix, bMacro = oc0.bMacro, burstRelief = oc0.burstRelief;
    float fHuge = oc0.fHuge, fMeso = oc0.fMeso, fCell = oc0.fCell, fPuff = oc0.fPuff, fFine = oc0.fFine, ridgeConv = oc0.ridgeConv;

    // Coarse wind & baseline lookup for flow-aligned curved streamlines
    float4 st0 = state0.SampleLevel(wrapLinear, geoUV(gn), 0);
    float2 uvWind0 = (st0.ba * 255.0 - 128.0) * .25;
    float3 gEast = normalize(cross(gn, float3(0, 1, 0)) + float3(0, 0, 1e-5));
    float3 gNorth = cross(gEast, gn);
    float3 windVec = gEast * uvWind0.x + gNorth * uvWind0.y;
    float windSpd = length(windVec);
    float3 windDir = windSpd > .5 ? windVec / windSpd : gEast;
    if (stormTangW > .02)
        windDir = normalize(lerp(windDir, normalize(stormTang + float3(1e-5,0,0)), saturate(stormTangW * 1.30)));
    float3 crossDir = normalize(cross(windDir, gn) + float3(1e-5, 0, 0));

    // Step 3: Multi-Scale Fluid Curl Warp
    // Static v1 keeps exact oc0 warp; dynamic v2 advects warp octaves per layer so macro
    // cloud bays & peninsulas translate cleanly instead of sticking to ground coordinates!
    float warpDamp = 1.0 - .82 * stormNear;
    float3 warpMacro = ((n0 - .5) * 95.0 + (n1.yzx - .5) * 58.0) * warpDamp;
    float3 warpMeso  = ((n2 - .5) * 34.0 + (n3.yzx - .5) * 18.0 + (n4 - .5) * 8.5 + (n5.yzx - .5) * 4.0) * warpDamp;
    float3 wMacL = warpMacro, wMesL = warpMeso;
    float3 wMacM = warpMacro, wMesM = warpMeso;
    float3 wMacH = warpMacro;
    float3 n1M = n1 - .5, n2M = n2 - .5;
    float3 n0H = n0 - .5, n1H = n1 - .5, n2H = n2 - .5;
    float fMesoW = fMeso, fCellW = fCell;
    [branch] if (dyn) {
        wMacL = 0; wMesL = 0; wMacM = 0; wMesM = 0; wMacH = 0;
        n1M = 0; n2M = 0; n0H = 0; n1H = 0; n2H = 0;
        fMesoW = 0; fCellW = 0;
        [loop] for (int phW = 0; phW < 2; phW++) {
            float wp  = phW == 0 ? phW0 : phW1;
            float wpH = phW == 0 ? phHW0 : phHW1;
            if (wp > .005) {
                float3 oPh = phW == 0 ? off0 : off1;
                float3 pWL = (phW == 0 ? gnL0 : gnL1) * 6371.0 + oPh;
                float3 wn0 = vnoise3(rotA(pWL) * (1.0 / 620.0));
                float3 wn1 = vnoise3(rotB(pWL) * (1.0 / 270.0) + .35 * (wn0 - .5) + float3(3.1,7.4,2.8));
                float3 wn2 = vnoise3(rotC(pWL) * (1.0 / 122.0) + .32 * (wn1.yzx - .5) + float3(8.2,1.9,5.3));
                float3 wn3 = vnoise3(rotA(pWL) * (1.0 / 55.0)  + .28 * (wn2.zxy - .5) + float3(2.7,9.3,6.1));
                float3 wn4 = vnoise3(rotB(pWL) * (1.0 / 25.5)  + .24 * (wn3.yzx - .5) + float3(6.4,3.7,9.5));
                float3 wn5 = vnoise3(rotC(pWL) * (1.0 / 13.0)  + .20 * (wn4.zxy - .5) + float3(1.5,8.6,4.2));
                wMacL += wp * (((wn0 - .5) * 95.0 + (wn1.yzx - .5) * 58.0) * warpDamp);
                wMesL += wp * (((wn2 - .5) * 34.0 + (wn3.yzx - .5) * 18.0 + (wn4 - .5) * 8.5 + (wn5.yzx - .5) * 4.0) * warpDamp);
                fMesoW += wp * ((wn1.x - .5) * .90 + (wn2.x - .5) * 1.20 + (wn2.z - .5) * .45);
                fCellW += wp * ((wn3.x - .5) * 1.30 + (wn3.y - .5) * .65);

                float3 pWM = (phW == 0 ? gnM0 : gnM1) * 6371.0 + oPh;
                float3 mn0 = vnoise3(rotA(pWM) * (1.0 / 620.0));
                float3 mn1 = vnoise3(rotB(pWM) * (1.0 / 270.0) + .35 * (mn0 - .5) + float3(3.1,7.4,2.8));
                float3 mn2 = vnoise3(rotC(pWM) * (1.0 / 122.0) + .32 * (mn1.yzx - .5) + float3(8.2,1.9,5.3));
                float3 mn3 = vnoise3(rotA(pWM) * (1.0 / 55.0)  + .28 * (mn2.zxy - .5) + float3(2.7,9.3,6.1));
                float3 mn4 = vnoise3(rotB(pWM) * (1.0 / 25.5)  + .24 * (mn3.yzx - .5) + float3(6.4,3.7,9.5));
                float3 mn5 = vnoise3(rotC(pWM) * (1.0 / 13.0)  + .20 * (mn4.zxy - .5) + float3(1.5,8.6,4.2));
                wMacM += wp * (((mn0 - .5) * 95.0 + (mn1.yzx - .5) * 58.0) * warpDamp);
                wMesM += wp * (((mn2 - .5) * 34.0 + (mn3.yzx - .5) * 18.0 + (mn4 - .5) * 8.5 + (mn5.yzx - .5) * 4.0) * warpDamp);
                n1M += wp * (mn1 - .5);
                n2M += wp * (mn2 - .5);
            }
            if (wpH > .005) {
                float3 oPhH = phW == 0 ? offH0 : offH1;
                float3 pWH = (phW == 0 ? gnH0 : gnH1) * 6371.0 + oPhH;
                float3 hn0 = vnoise3(rotA(pWH) * (1.0 / 620.0));
                float3 hn1 = vnoise3(rotB(pWH) * (1.0 / 270.0) + .35 * (hn0 - .5) + float3(3.1,7.4,2.8));
                float3 hn2 = vnoise3(rotC(pWH) * (1.0 / 122.0) + .32 * (hn1.yzx - .5) + float3(8.2,1.9,5.3));
                wMacH += wpH * (((hn0 - .5) * 95.0 + (hn1.yzx - .5) * 58.0) * warpDamp);
                n0H += wpH * (hn0 - .5);
                n1H += wpH * (hn1 - .5);
                n2H += wpH * (hn2 - .5);
            }
        }
    }
    float3 warpLow = (wMacL * .88 + wMesL) / 6371.0;
    warpLow -= gnSwirl * dot(warpLow, gnSwirl);
    float3 gnLow = normalize(gnSwirl + warpLow);

    float3 warpMid = (wMacM * 1.08 + wMesM * .95 + windDir * (n1M.z * 86.0 + n2M.y * 36.0) * warpDamp) / 6371.0;
    warpMid -= gnSwirl * dot(warpMid, gnSwirl);
    float3 gnMid = normalize(gnSwirl + warpMid);

    float3 warpHigh = (wMacH * 1.24 + windDir * (n0H.z * 155.0 + n1H.y * 84.0 + n2H.x * 38.0) * warpDamp
                    + crossDir * (n2H.z * 42.0) * warpDamp) / 6371.0;
    warpHigh -= gnSwirl * dot(warpHigh, gnSwirl);
    float3 gnHigh = normalize(gnSwirl + warpHigh);

    // Sample ERA5 fields independently for Low, Mid, and High levels (pre-blended in ASVR v2)
    float2 uvLow  = geoUV(gnLow);
    float4 layLow  = layers0.SampleLevel(wrapLinear, uvLow, 0);
    float4 semLow  = replaySem.SampleLevel(wrapLinear, uvLow, 0);
    float4 vertLow = replayVert.SampleLevel(wrapLinear, uvLow, 0);

    float2 uvMid  = geoUV(gnMid);
    float4 layMid  = layers0.SampleLevel(wrapLinear, uvMid, 0);
    float4 stMid   = state0.SampleLevel(wrapLinear, uvMid, 0);
    float4 semMid  = replaySem.SampleLevel(wrapLinear, uvMid, 0);
    float4 vertMid = replayVert.SampleLevel(wrapLinear, uvMid, 0);

    float2 uvHigh  = geoUV(gnHigh);
    float4 layHigh  = layers0.SampleLevel(wrapLinear, uvHigh, 0);
    float4 stHigh   = state0.SampleLevel(wrapLinear, uvHigh, 0);
    float4 vertHigh = replayVert.SampleLevel(wrapLinear, uvHigh, 0);

    float lwpLow  = layLow.a * layLow.a;
    float lwpMid  = layMid.a * layMid.a;
    float iwpMid  = stMid.r * stMid.r;
    float iwpHigh = stHigh.r * stHigh.r;

    // Mesoscale regime pockets & high-latitude polar stratus blend
    float windAni = smoothstep(3.5, 14.0, windSpd);
    float polarW = .76 * smoothstep(.64, .82, abs(gn.y));
    float w0 = semLow.r * (1.0 - polarW);
    float w1 = semLow.g * (1.0 - polarW);
    float w3 = semLow.b;
    float w2 = saturate(1.0 - w0 - w1 - w3);
    float shiftCO = .54 * saturate(min(w0, w1) * 4.0 + .40 * w0 * smoothstep(.18, .66, vertLow.g)) * tanh(2.0 * fMesoW + .85 * fCellW);
    w0 = max(.001, w0 - shiftCO); w1 = max(.001, w1 + shiftCO);
    float shiftCS = .28 * saturate(min(w2, w3) * 3.5 + .22 * w3) * tanh(1.6 * fCellW);
    w2 = max(.001, w2 + shiftCS); w3 = max(.001, w3 - shiftCS);
    float wSum = w0 + w1 + w2 + w3;
    w0 /= wSum; w1 /= wSum; w2 /= wSum; w3 /= wSum;

    // =================== LOW LAYER (3.0 km) — Single-Loop Dual-Phase Flow-Advected ===================
    float closedZ = 0, crownClosed = .35, closedCarve = 0;
    float openZ = 0, crownOpen = .35, cumulusZ = 0, crownCumulus = .35;
    float streetsZ = 0, crownStreets = .35, polarStratus = 0, crownPolar = .35, polarRibbon = 0;
    float fMesoL = 0, fCellL = 0, fPuffL = 0, fFineL = 0, fHugeL = 0;
    float sumW = max(.5, phW0 + phW1);
    [loop] for (int phL = 0; phL < 2; phL++) {
        float wPh = phL == 0 ? phW0 : phW1;
        if (wPh > .005) {
            float tauPh = phL == 0 ? tau0 : tau1;
            float3 gnL = phL == 0 ? gnL0 : gnL1;
            float3 oPh = phL == 0 ? off0 : off1;
            float3 swL = gnSwirl, d1a, d1b; float d2a, d2b, d2c;
            if (dyn) replayStormSwirl(gnL, tauPh, swL, d1a, d1b, d2a, d2b, d2c);
            ReplayOct oL = oc0;
            if (dyn) oL = evalReplayOctaves(swL * 6371.0 + oPh);
            float cZ, crC, cc, oZ, crO, cuZ, crCu, stZ, crSt, pS, crP, pR;
            evalReplayLowDetail((swL * 6371.0 + oPh)*cloudFrequency(), (gnL * 6371.0 + oPh)*cloudFrequency(), oL, windDir, crossDir, windAni, stormTangW, polarW, w0, w1, w2, w3, layLow.r, vertLow.g,
                                cZ, crC, cc, oZ, crO, cuZ, crCu, stZ, crSt, pS, crP, pR);
            closedZ += wPh * cZ;
            crownClosed += wPh * (crC - .35);
            closedCarve += (wPh * cc) / sumW;
            openZ += wPh * oZ;
            crownOpen += wPh * (crO - .35);
            cumulusZ += wPh * cuZ;
            crownCumulus += wPh * (crCu - .35);
            streetsZ += wPh * stZ;
            crownStreets += wPh * (crSt - .35);
            polarStratus += wPh * pS;
            crownPolar += wPh * (crP - .35);
            polarRibbon += wPh * pR;
            fHugeL += wPh * oL.fHuge;
            fMesoL += wPh * oL.fMeso;
            fCellL += wPh * oL.fCell;
            fPuffL += wPh * oL.fPuff;
            fFineL += wPh * oL.fFine;
        }
    }
    crownClosed = saturate(crownClosed);
    crownOpen = saturate(crownOpen);
    crownCumulus = saturate(crownCumulus);
    crownStreets = saturate(crownStreets);
    crownPolar = saturate(crownPolar);

    float zLowSub = w0 * closedZ + w1 * openZ + w2 * cumulusZ + w3 * streetsZ;
    float zLow = lerp(zLowSub, polarStratus, polarW);
    float crownLow = lerp(w0 * crownClosed + w1 * crownOpen + w2 * crownCumulus + w3 * crownStreets, crownPolar, polarW);

    float rLow = layLow.r;
    float lowAmp = .72 * (1.0 - .18 * rLow * rLow) + .24 * w1 + .26 * w2 + .34 * polarW;
    float lowGain = lerp(2.05, 2.55, polarW);
    float lowBias = lerp(.48 + .07 * w2, .41, polarW);
    float lowCov = smoothstep(.015, .10, rLow) * saturate(lowBias + (rLow - .5) * lowGain + lowAmp * zLow);
    lowCov *= cloudRamp(.06 + .04 * w2, .22 + .05 * w2, lowCov);

    // =================== MID LAYER (11.5 km) — Single-Loop Dual-Phase Flow-Advected ===================
    float wConv = semMid.a * (1.0 - polarW * .75);
    float wFront = 1.0 - wConv;
    float midRibbon = 0, midFine = 0, convCluster = 0, fHugeM = 0;
    float3 ribDir = normalize(windDir * .88 + crossDir * .22);
    [loop] for (int phM = 0; phM < 2; phM++) {
        float wPh = phM == 0 ? phW0 : phW1;
        if (wPh > .005) {
            float tauPh = phM == 0 ? tau0 : tau1;
            float3 gnM = phM == 0 ? gnM0 : gnM1;
            float3 oPh = phM == 0 ? off0 : off1;
            float3 swM = gnSwirl, d1a, d1b; float d2a, d2b, d2c;
            if (dyn) replayStormSwirl(gnM, tauPh, swM, d1a, d1b, d2a, d2b, d2c);
            ReplayOct oM = oc0;
            if (dyn) oM = evalReplayOctaves(swM * 6371.0 + oPh);
            float3 pM = swM * 6371.0 + oPh + float3(431.0, -287.0, 193.0);
            float mR = 0;
            [branch] if (layMid.g > .02)
                mR = flowStreak3((gnM * 6371.0 + oPh + float3(431.0, -287.0, 193.0))*cloudFrequency(), ribDir, crossDir, 16.0, oM.lenMod * 1.20, oM.widthMix,
                                 (oM.n1.z - .5) * 1.4, (oM.n1.yzx - .5) * 58.0 + (oM.n2 - .5) * 20.0);
            float3 mf = vnoise3(rotB(pM*cloudFrequency()) * (1.0 / 12.0) + .20 * (oM.n4 - .5));
            midRibbon += wPh * mR;
            midFine += wPh * ((mf.x - .5) * 1.00 + (oM.n6.z - .5) * .56 + (oM.n7.z - .5) * .30);
            convCluster += wPh * (.52 * oM.fMeso + .85 * oM.fCell + .78 * (oM.ridgeConv - .45) + .62 * (mf.y - .48) + .40 * (oM.n6.x - .5) + .22 * (oM.n7.y - .5));
            fHugeM += wPh * oM.fHuge;
        }
    }
    float fHugeUse = dyn ? fHugeM : fHuge;
    float midRibW = 1.88 * lerp(.75, 1.0, smoothstep(.08, .35, layMid.g));
    float zMid = wFront * (midRibW * midRibbon + .48 * fHugeUse + .42 * fMesoL + .34 * fCellL + .68 * midFine)
               + wConv * (1.35 * convCluster + .36 * fHugeUse);
    float rMid = layMid.g;
    float midAmp = .78 * (1.0 - .18 * rMid * rMid) + .16 * wConv;
    float midGain = lerp(2.05, 2.60, wFront);
    float midBias = lerp(.46, .42, wFront);
    float midCov = smoothstep(.016, .10, rMid) * saturate(midBias + (rMid - .5) * midGain + midAmp * zMid);
    midCov *= cloudRamp(.03, .24, midCov);

    // =================== HIGH / CIRRUS LAYER (22.0 km) — Single-Loop Dual-Phase Flow-Advected ===================
    float wCirrus = vertHigh.a;
    float wVeil = 1.0 - wCirrus;
    float ciRibbon = 0, ciOutflow = 0, ciFine = 0;
    [loop] for (int phH = 0; phH < 2; phH++) {
        float wPh = phH == 0 ? phHW0 : phHW1;
        if (wPh > .005) {
            float tauPh = phH == 0 ? tauH0 : tauH1;
            float3 gnH = phH == 0 ? gnH0 : gnH1;
            float3 oPhH = phH == 0 ? offH0 : offH1;
            float3 swH = gnSwirl, d1a, d1b; float d2a, d2b, d2c;
            if (dyn) replayStormSwirl(gnH, tauPh, swH, d1a, d1b, d2a, d2b, d2c);
            ReplayOct oH = oc0;
            if (dyn) oH = evalReplayOctaves(swH * 6371.0 + oPhH);
            float3 pH = swH * 6371.0 + oPhH + float3(-519.0, 347.0, -409.0);
            float cR = 0, cO = 0;
            [branch] if (layHigh.b > .02 || stormTangW > .03 || stormOutW > .03) {
                float ciL = lerp(oH.lenMod * 1.30, 1.45 * lerp(.65, 1.45, oH.n1.y), saturate(stormTangW));
                float ciMix = lerp(oH.widthMix, saturate(.25 + .75 * oH.n2.z), saturate(stormTangW));
                cR = flowStreak3((gnH * 6371.0 + oPhH + float3(-519.0, 347.0, -409.0))*cloudFrequency(), windDir, crossDir, 14.5, ciL, ciMix,
                                 (oH.n0.y - .5) * 1.5, (oH.n0 - .5) * 64.0 + (oH.n2.yzx - .5) * 24.0);
                if (stormOutW > .04) {
                    float3 outDir = normalize(lerp(windDir, normalize(stormOutTang + float3(1e-5, 0, 0)), saturate(stormOutW * 1.35)));
                    float3 outCross = normalize(cross(outDir, gn) + float3(1e-5, 0, 0));
                    cO = flowStreak3((gnH * 6371.0 + oPhH + float3(277.0, 613.0, -181.0))*cloudFrequency(), outDir, outCross, 13.0, 1.65, .25,
                                     (oH.n1.x - .5) * 1.2, (oH.n0 - .5) * 48.0);
                }
            }
            float3 hf = vnoise3(rotC(pH*cloudFrequency()) * (1.0 / 10.5) + .22 * (oH.n4.zxy - .5));
            ciRibbon += wPh * cR;
            ciOutflow += wPh * cO;
            ciFine += wPh * ((hf.x - .5) * 1.00 + ((1.0 - 2.0 * abs(hf.y - .5)) - .704) * 1.05 + (oH.n7.x - .5) * .24);
        }
    }
    float zHigh = wCirrus * (2.00 * ciRibbon + .72 * ciFine + .28 * fPuffL)
                + wVeil * (.48 * fMesoL + .55 * convCluster + 1.48 * ciRibbon + .58 * ciFine);
    float rHigh = layHigh.b;
    float highCov = smoothstep(.018, .12, rHigh) * saturate(.40 + (rHigh - .5) * 1.65 + .95 * zHigh);
    highCov *= cloudRamp(.01, .28, highCov);

    // Remap aliases for storm loop below (rotates spiral arms coherently in dynamic v2!)
    fMeso = fMesoL; fCell = fCellL; fPuff = fPuffL; fFine = fFineL;
    if (dyn) fHuge = fHugeL;

    // =================== REALISTIC MODIS/ISS HURRICANES (SPIRAL-ALIGNED MULTI-SCALE 3D TOPOGRAPHY!) ===================
    float stormBoostLwp = 0, stormBoostIwp = 0, stormEye = 0, stormWall = 0, stormCdo = 0, stormBandBoost = 0;
    int nS = min(3, (int)(northPole.w + .5));
    [loop] for (int s = 0; s < nS; s++) {
        float3 sc = stormCore[s].xyz;
        float3 d3 = gn - sc;
        float rKm = length(d3) * 6371.0;
        const float BAND_OUTER = 1040.0;
        if (rKm < BAND_OUTER) {
            float peak = stormCore[s].w;
            float eyeR = max(11.0, stormAxis[s].w);
            float3 ax = stormAxis[s].xyz;
            float3 ay = cross(sc, ax);
            float lx = dot(d3, ax) * 6371.0;
            float ly = dot(d3, ay) * 6371.0;
            float hemi = sc.y >= 0 ? 1.0 : -1.0;
            float ang = atan2(ly, lx) * hemi;

            float bandCut = smoothstep(BAND_OUTER, BAND_OUTER * .32, rKm);
            float catScale = smoothstep(16.0, 46.0, peak);
            float sPhase = (float)s * 2.31 + dot(sc, float3(3.1, 5.7, 2.3));
            float angSpin = dyn ? (smoothstep(14.0, 44.0, peak) * 0.000095 * exp(-rKm / 340.0) * smoothstep(BAND_OUTER, BAND_OUTER * .32, rKm) * tBake) : 0.0;
            ang -= angSpin;
            float outFade = smoothstep(eyeR * 1.0, eyeR * 4.2, rKm);
            float rOrg = max(0.0, rKm + outFade * (145.0 * fMeso + 68.0 * fCell + 28.0 * fPuff));
            float asym = max(.36, .56 + .42 * cos(ang - sPhase) + .20 * cos(2.0 * ang - sPhase * 1.55));
            float plumeDir = saturate(.45 + .55 * cos(ang - sPhase));

            float battlement = dyn ? (.22 * fCellL + .18 * fPuffL) : (.18 * (n3.y - .5) + .14 * (n4.y - .5) + .08 * (n5.x - .5));
            float rho = rKm / eyeR + battlement;
            float eyeStr = smoothstep(28.0, 42.0, peak);
            float eye = saturate((1.02 - rho) * 1.70) * eyeStr;
            float stadiumSlope = smoothstep(.28, 2.05, rho);
            // Organic fibrous eyewall mesovortices blending seamlessly into CDO spiral bands (NO hard clay caldera!)
            float wallAzim = .72 + .28 * cos(ang - sPhase + .8) + (dyn ? (.26 * fCellL) : (.26 * (n3.x - .5)));
            float wallIn = smoothstep(.78, 1.62, rho);
            float wallOut = exp(-pow(max(0.0, rho - 1.62) / 3.8, 1.65));
            float wall = wallIn * wallOut * saturate(wallAzim) * smoothstep(22.0, 36.0, peak);

            // Multi-scale logarithmic spiral arms (primary broad 2-arm + secondary thin wind-sheared spiral filaments!)
            float logArm1 = sin(ang + 2.15 * log(max(rKm, eyeR) / eyeR) + 1.35 * fMeso + .55 * fCell);
            float logArm2 = sin(2.0 * ang + 3.60 * log(max(rKm, eyeR) / eyeR) + 1.75 * fCell + sPhase);
            float spiralRidge = saturate(.46 + .76 * ciRibbon + .40 * logArm1 + .24 * logArm2);
            float spiralOuter = saturate(.42 + .82 * ciRibbon + .48 * logArm1 + .38 * fCell + .26 * fFine);

            float cdoR = (102.0 + peak * 1.75) * asym;
            float cdoEnv = exp(-pow(max(0.0, rOrg - eyeR * .8) / cdoR, 1.42)) * bandCut;
            float cdoMoat = lerp(1.0, smoothstep(.08, .62, spiralOuter), smoothstep(cdoR * .86, cdoR * 1.58, rKm));
            float cdo = cdoEnv * (.82 + .22 * saturate(.5 + .38 * ciRibbon + .35 * fCell)) * cdoMoat * (.40 + .60 * catScale);

            float bandEnv = exp(-pow(rOrg / ((295.0 + peak * 4.6) * asym), 1.32))
                          * smoothstep(eyeR * 1.6, eyeR * 4.2, rKm) * bandCut * (.45 + .55 * catScale);
            float swBand = smoothstep(.18, .72, spiralOuter) * bandEnv;

            // High 22 km ANTICYCLONIC silky cirrus outflow crossing ABOVE lower cyclonic inflow bands!
            float outEnv = exp(-pow(rOrg / ((430.0 + peak * 6.2) * lerp(.64, 1.50, plumeDir)), 1.20))
                         * smoothstep(eyeR * 1.1, eyeR * 3.0, rKm) * bandCut * (.48 + .52 * catScale);
            float outStream = lerp(ciRibbon, ciOutflow, saturate(stormOutW * 1.65));
            float outFib = smoothstep(.14, .74, .44 + 1.28 * outStream + .32 * ciFine) * outEnv;

            float fillL = saturate(max(wall, max(cdo * .92, swBand * .90)));
            float fillM = saturate(max(wall, max(cdo * .94, swBand * .80)));
            // Preserve crisp silky fibrous texture & smooth outflow canopy inside upper 22 km deck!
            float cdoFib = .70 + .30 * saturate(.45 + 1.05 * outStream + .44 * ciFine);
            float fillH = saturate(max(wall * .96, max(cdo * cdoFib * (.78 + .22 * plumeDir), outFib * .96)));

            // Deep clear stadium eye revealing low-level marine stratocumulus floor inside Cat 4/5 eyes (matches MODIS Irma!)
            float eyeFloorL = lerp(.34, .62, saturate(.5 + .45 * fPuff + .35 * ciRibbon));
            lowCov  = saturate((lowCov  + (1.0 - lowCov)  * fillL) * (1.0 - eye * (1.0 - eyeFloorL)));
            midCov  = saturate((midCov  + (1.0 - midCov)  * fillM) * (1.0 - eye * .94));
            highCov = saturate((highCov + (1.0 - highCov) * fillH) * (1.0 - eye * .97));

            stormBoostLwp = max(stormBoostLwp, .74 * wall + .56 * cdo + .28 * swBand);
            stormBoostIwp = max(stormBoostIwp, .92 * wall + .70 * cdo * cdoFib + .30 * swBand + .26 * outFib);
            stormWall = max(stormWall, wall);

            // RICH MULTI-SCALE BUBBLING CDO TOPOGRAPHY & RADIATING GRAVITY WAVES ACROSS THE ENTIRE HURRICANE!
            // Eliminates the "waxy/doughy CDO vs. crunchy eye" gap: distributes crisp spiral-aligned convective
            // domes (50-80 km, 20-35 km, and 6-14 km overshooting turrets) + radiating outflow ribs everywhere!
            float spiralHeight = smoothstep(.10, .90, spiralRidge);
            float gwWin = smoothstep(eyeR * 1.8, eyeR * 4.5, rKm) * cdoEnv;
            float gravWave = .5 + .5 * sin(rKm * .23 + 2.2 * fMeso + 1.5 * fCell); // ~27 km radiating outflow waves
            float outRibs  = saturate(.50 + 1.28 * outStream);
            float giantDome = pow(saturate(plumeDir * .55 + .45 * (dyn ? saturate(.5 + .5 * fMesoL) : n2.x)), 1.45) * cdoEnv;
            float hotTowers = pow(saturate(spiralRidge * .42 + .34 * (dyn ? saturate(.5 + .6 * fPuffL) : ridgeConv) + .24 * (dyn ? saturate(.5 + .7 * fFineL) : n5.y)), 1.75) * cdoEnv;
            float mesoTowers = pow(saturate(spiralRidge * .36 + .32 * (dyn ? saturate(.5 + .5 * fCellL) : n3.x) + .32 * (dyn ? saturate(.5 + .55 * fPuffL) : n4.y)), 1.85) * cdoEnv;
            float turretPops = pow(saturate(spiralRidge * .34 + .32 * (dyn ? saturate(.5 + .6 * fPuffL) : n5.x) + .34 * (dyn ? saturate(.5 + .7 * fFineL) : n6.y)), 2.05) * cdoEnv;
            float canopyH = cdo * (.16 + .40 * spiralHeight + .20 * giantDome + .18 * gravWave * gwWin + .18 * outRibs)
                          + .58 * hotTowers + .42 * mesoTowers + .32 * turretPops + .06 * outFib;
            float bandCrest = swBand * (.22 + .58 * pow(spiralHeight, 1.25) * (.55 + .45 * bMacro) + .30 * burstRelief);
            // Smooth continuous eyewall-to-CDO dome transition (blends seamlessly into bubbling CDO!)
            float wallH = wall * (.72 + .26 * spiralHeight);
            float coreH = max(wallH, max(canopyH, bandCrest)) * lerp(.06, 1.0, lerp(1.0, stadiumSlope, eyeStr));
            stormCdo  = max(stormCdo, coreH);
            stormEye  = max(stormEye, eye);
            stormBandBoost = max(stormBandBoost, bandCrest);
        }
    }

    // =================== HONEST PHYSICAL ALPHA + CRISP CUMULUS CORES & SILKY STRATUS ===================
    // Establish occupied area before optical depth, using the downscaled
    // ERA5 layer fractions after storm, cell and deck shaping. Do not let
    // water path alone turn a trace of cloud into a local cloud bank.
    lowCov *= smoothstep(.025,.10,lowCov);
    midCov *= smoothstep(.025,.10,midCov);
    highCov *= smoothstep(.025,.10,highCov);
    float lwpModL = exp(.85 * clamp((crownLow - .48) * 1.6 + .28 * fMeso, -1.2, 1.2));
    float puffFactor = saturate(w1 + w2 + w3 * .80 + polarW * .45);
    float covOptL = lerp(pow(lowCov, 1.05), smoothstep(.04, .64, lowCov), puffFactor * .74);
    float lwpLocL = saturate((lwpLow / max(.18, rLow) * lwpModL + stormBoostLwp) * covOptL * (1.0 - stormEye * .26));

    float lwpModM = exp(.78 * clamp(zMid + .20 * fMeso, -1.1, 1.1));
    float lwpLocM = saturate((lwpMid / max(.20, rMid) * lwpModM + stormBoostLwp * .75) * pow(midCov, 1.0) * (1.0 - stormEye * .86));
    float iwpLocM = saturate((iwpMid / max(.20, rMid) * lwpModM + stormBoostIwp * .60) * pow(midCov, 1.05) * (1.0 - stormEye * .90));

    float iwpModH = exp(.85 * clamp(zHigh, -1.1, 1.1));
    float iwpLocH = saturate((iwpHigh / max(.22, rHigh) * iwpModH + stormBoostIwp) * pow(highCov, 1.08) * (1.0 - stormEye * .92));

    float thick0 = clamp(vertLow.g * 4.5 - vertLow.r * 3.0, .30, 2.2);
    float baseModL = exp(.42 * clamp((crownLow - .48) * 1.45 + .38 * fCell, -1.2, 1.2));
    float tauLow = covOptL * (155.0 * lwpLocL + (1.85 + 1.15 * w0 + .75 * polarW) * thick0 * pow(covOptL, 1.08) * baseModL);
    float lowAlpha = saturate(lerp(lowCov, covOptL, .58 * puffFactor) * (1.0 - exp(-.64 * tauLow)) * (1.0 - .48 * closedCarve));

    float baseModM = exp(.42 * clamp(zMid, -1.2, 1.2));
    float tauMid = midCov * (135.0 * lwpLocM + 36.0 * iwpLocM + (1.75 + 1.15 * wConv) * pow(midCov, 1.10) * baseModM);
    float midAlpha = saturate(midCov * (1.0 - exp(-.64 * tauMid)));

    float baseModH = exp(.52 * clamp(zHigh, -1.3, 1.3));
    float tauHigh = highCov * (38.0 * iwpLocH + (.42 + .58 * wVeil) * pow(highCov, 1.10) * baseModH);
    float highAlpha = saturate(highCov * (1.0 - exp(-.74 * tauHigh)) * lerp(.95, .64, wCirrus));

    // Long-tail physical 3D cloud-top topography: silky billowing sheets (0.18-0.78), wind-aligned
    // frontal crests, and rare anomalous convective towers & 22 km cyclone walls (0.80-1.00)!
    float lowH = (vertLow.g * .18 + .64 * crownLow) * smoothstep(.04, .42, lowAlpha);
    float midFrontH = .18 + .38 * saturate(.5 + .45 * midRibbon + .45 * midFine + .35 * fCell) * (.62 + .38 * bMacro) + .34 * burstRelief;
    float midConvH  = .20 + .28 * vertMid.b + .54 * burstRelief * (.45 + .55 * saturate(.5 + convCluster));
    float midH = lerp(midFrontH, midConvH, wConv) * smoothstep(.04, .42, midAlpha);
    float stormH = saturate(stormCdo);
    float topRelief = saturate(max(max(lowH * .72, midH * .86), stormH));

    return float4(lowAlpha, midAlpha, highAlpha, topRelief);
}

// Smooth 4-step Parallax Occlusion Raymarch (POM) over the 16384x8192 mipmapped heightfield!
// Eliminates single-step pixel tearing at grazing angles while rendering genuine 3-11 km vertical
// cloud walls & towering 22 km hurricane eyewalls with silky curved silhouettes!
float4 replayPOM(float3 gn, float3 n, float3 d, float foot, float dispKm, float4 chW, int layerIdx, out float3 gnOut) {
    float cosV = max(.28, abs(dot(n, d)));
    float3 vTan = d - n * dot(d, n);
    float spanKm = min(dispKm / cosV, 26.0);
    float3 vStep = geographic(vTan) * (spanKm / ((eye.w / 1000.0) * 4.0));
    float3 cur = gn - vStep * 4.0;
    float prevH = 0, prevZ = 1.0, hitT = 1.0;
    bool hit = false;
    [loop] for (int k = 0; k <= 4; k++) {
        float z = 1.0 - k * .25;
        float4 s = replayAtlasRaw(normalize(cur), foot, layerIdx);
        float h = dot(s, chW);
        if (!hit && h >= z) {
            float denom = max(.001, (h - z) - (prevH - prevZ));
            float fracK = saturate((prevZ - prevH) / denom);
            hitT = k > 0 ? ((k - 1.0 + fracK) * .25) : 0.0;
            hit = true;
            break;
        }
        prevH = h;
        prevZ = z;
        cur += vStep;
    }
    gnOut = normalize(gn - vStep * (4.0 * (1.0 - hitT)));
    return replaySampleLEO(gnOut, foot, layerIdx);
}

// View-direction-aware aerial perspective haze: clean blue daylight air transitioning smoothly into night,
// with a very subtle directional sunset horizon blush (stronger looking toward sun, restrained from GEO!).
float3 replayHazeCol(float e, float mu) {
    float3 dayHaze = float3(.48, .70, .94);
    float3 duskHaze = float3(.02, .05, .14);
    float dirBoost = .45 + .75 * pow(saturate(mu), 2.0);
    float3 blushBelt = float3(.15, .065, .028) * exp(-pow((e - .018) / .042, 2.0)) * dirBoost;
    return lerp(duskHaze, dayHaze, smoothstep(.008, .22, e)) + blushBelt;
}

// Soot-free 3-tap smooth analytic normal map + consistent 5-step sunward heightfield shadow march!
// Uses replaySmoothHeight and compares shadow taps against consistent
// raw atlas height h0Raw -> crisp sunlit cumulus puffs & sweeping shadows, ZERO charcoal spray-paint!
void replayReliefLight(float3 gn, float3 sunGeo, float e, float foot, float reliefM, float4 chW,
                       int layerIdx, float grazing, out float slope, out float selfShadow) {
    slope = 0;
    selfShadow = 0;
    float3 gE = normalize(cross(gn, float3(0, 1, 0)) + float3(0, 0, 1e-5));
    float3 gN = cross(gE, gn);
    float dM = clamp(foot * 1.05, 650.0, 12000.0);
    float dA = dM / eye.w;
    float hC = replaySmoothHeight(gn, foot, chW, layerIdx);
    float hE = replaySmoothHeight(normalize(gn + gE * dA), foot, chW, layerIdx);
    float hN = replaySmoothHeight(normalize(gn + gN * dA), foot, chW, layerIdx);
    float rEff = reliefM * (1.0 - .22 * grazing);
    float3 bN = normalize(gn - gE * ((hE - hC) * rEff / dM) - gN * ((hN - hC) * rEff / dM));
    slope = clamp(dot(bN, sunGeo) - e, -.68, .65);

    // 5-step sunward shadow march using matched raw atlas baseline h0Raw (ZERO spurious speckle!)
    float3 sTan = sunGeo - gn * e;
    float stLen = length(sTan);
    if (stLen > 1e-4 && e < .68) {
        float h0Raw = dot(replayAtlasRaw(gn, max(foot, 1100.0), layerIdx), chW);
        float3 sDir = sTan / stLen;
        float tanE = max(.032, max(0.0, e) / max(.20, stLen));
        float stepM = clamp(foot * 2.1, 2400.0, 14000.0);
        [loop] for (int k = 0; k < 5; k++) {
            float4 sTap = replayAtlasRaw(normalize(gn + sDir * (stepM / eye.w)), max(foot, stepM * .20), layerIdx);
            float hTap = dot(sTap, chW);
            float hRay = h0Raw + (stepM / max(2200.0, rEff)) * tanE;
            float occ = saturate((hTap - hRay) * 2.25);
            selfShadow = max(selfShadow, occ);
            stepM *= 2.00;
        }
    }
}

float3 oblique(float3 p) {
    // Reflect across an inclined plane to keep lengths unchanged.
    const float3 axis = float3(.36,.48,.8);
    return p-2*dot(p,axis)*axis;
}

// The same layer controls drive local density, sunlight and orbital shells.
float4 earthColumn(float3 n,float blend) {
    float4 layers,state;
    earthSample(n,blend,layers,state);
    float low = layers.r;
    float mid = layers.g;
    float bank = max(low,mid)+.65*min(low,mid)*(1-max(low,mid));
    float ice = layers.b*(.16+.30*smoothstep(.002,.11,state.x));
    return float4(low,mid,bank,ice);
}

// Displace the same billows in the flight and sunlight passes.
float3 earthOffset(float3 n) {
#ifdef ASVC_REPLAY
    float3 dir = geographic(flightAdvectLow(n));
#else
    float3 dir = n;
#endif
    return .61*(noise3(dir.zxy*(eye.w/217000)).abr-.5);
}

float4 earthWeather(float3 n, out float4 profile, out float shallowWeight, out float4 rows) {
    rows = 0;
    profile = 0;
    shallowWeight = 0;
    float3 gn = geographic(n);
    float4 layers,state;
#ifdef ASVC_REPLAY
    earthSample(gn,orbit.y,layers,state);
    float3 gnAdv = geographic(flightAdvectLow(n));
    // Weather anchors are hundreds of metres apart on both bodies.
    // Keep their modulation in metres too. Using Earth's angular scale
    // on Kerbin folds sub-step pockets into horizontal stripes.
    float3 q = gnAdv*(min(eye.w,6371000.0)/82000.0);
    float4 field0 = noise3(q);
    float bank = field0.a-.5;
    float pockets = noise3(q.zxy*2.31+.14*(field0.abr-.5)).b-.5;
    float2 ruv = geoUV(gn);
    float4 sem = replaySem.SampleLevel(wrapLinear, ruv, 0);
    float4 vert = replayVert.SampleLevel(wrapLinear, ruv, 0);
    // Typed ERA5 replay flight path (compiled cleanly without legacy ALU)
    float w0 = sem.r, w1 = sem.g, w3 = sem.b, w2 = saturate(1-w0-w1-w3);
    // Mirror the atlas regime mix. Sample along the local flow to organize
    // streets without rotating the entire planet's noise as winds change.
    float streets = bank;
    [branch] if (w3>.02) {
        float3 east = normalize(float3(-gn.z,0,gn.x)+float3(0,0,1e-5));
        float2 uvWind = (state.ba*255-128)*.25;
        float3 along = (east*uvWind.x+cross(east,gn)*uvWind.y)/max(4,length(uvWind));
        streets = lerp(bank,.5*(noise3(q+.16*along).a+noise3(q-.16*along).a)-.5,smoothstep(.02,.12,w3));
    }
    float mod = w0*(.65*bank+.35*pockets) + w1*(1.35*pockets+.75*bank)
              + w2*(1.15*bank+.85*pockets) + w3*(2.3*streets+.35*pockets);
    float hasStorm = step(.5, northPole.w);
    float rho0 = length(gn-stormCore[0].xyz)*6371.0/max(10.0, stormAxis[0].w);
    float sEye = hasStorm*saturate((1.24-rho0)*1.7)*smoothstep(22.0,34.0,stormCore[0].w);
    float sWall = hasStorm*exp(-pow((rho0-1.65)/.62,2))*smoothstep(18.0,30.0,stormCore[0].w);
    float lowR = saturate((layers.r+(1-layers.r)*sWall)*(1-sEye*.96));
    float midR = saturate((layers.g+(1-layers.g)*sWall)*(1-sEye*.96));
    // Filter regional optical support in the same moving layer frames as
    // orbit. Retain live local humidity, stability and convective detail.
    float midSupport = 1;
    [branch] if (orbit.w>0) {
        float2 masks = flightMasks(n,gn);
        float lowMask = masks.x, midMask = masks.y;
        midSupport = layerPresence(midMask);
        lowR = sqrt(lowMask)*(.65+.35*lowR)*layerPresence(lowMask);
        midR = sqrt(midMask)*(.65+.35*midR);
    }
    float supplyR = lowR + lowR*(1-lowR)*1.65*mod;
    // Gate deep cumulonimbus (convection()) by real ERA5 convective connectivity, conv_mid,
    // CAPE and storm eyewalls so fair-weather trade cumulus never spawns stray anvils.
    float deepConv = saturate(sem.a*.85 + vert.b*.95 + smoothstep(.18,.55,state.y)*.55 + sWall);
    float stableR = saturate(max(w0*(1-state.y*1.6) + .42*(1-sem.a), (1-smoothstep(.28,.65,deepConv))*.82));
    float coverR = smoothstep(.038,.17,lowR)*saturate(.12+.64*supplyR+.18*stableR);
    // ASVR stores the low base in units of 3 km. Convert to the march
    // coordinate only after decoding. Keep relief small on shallow decks.
    float baseM = max(50,3000*vert.r + bank*min(160,.18*max(0,4500*vert.g-3000*vert.r)));
    profile.x = max(220,4500*vert.g-baseM)/(layer.y-layer.x);
    // Favor connected, low-CAPE stratiform interiors. Preserve openings
    // along dry margins and in the open-cell and street regimes.
    float closedDeck = smoothstep(.35,.75,w0)*smoothstep(.29,.74,layers.r)
                     *(1-smoothstep(.12,.43,state.y));
    coverR = saturate(coverR+.105*layer.z*closedDeck);
    profile.y = saturate(w0+.38*w3);
    profile.z = deepConv;
    profile.w = saturate(w2+.6*w1);
    float baseR = (baseM-layer.x)/(layer.y-layer.x);
    float upperR = saturate(.40+.42*midR+.26*saturate(vert.b+sWall));
    float shield = 0;
#if ASVC_RAIN_SHIELD
    // Live t23 holds the blended low-level moisture pair. Restrict
    // nimbostratus to humid, precipitating overlaps of the two decks.
    // Follow the replay's fronts without filling regional clear slots.
    float2 moisture = replayAux0.SampleLevel(wrapLinear,ruv,0).rg;
    float wetBand = smoothstep(.04,.55,moisture.y)*smoothstep(.54,.88,moisture.x)
                  * smoothstep(.18,.62,min(lowR,midR))*saturate(midSupport);
    shield = wetBand*(1-smoothstep(.22,.72,state.y))
                 *smoothstep(-.38,.25,bank+.52*pockets);
    profile.y = lerp(profile.y,1,shield);
    profile.x *= 1+.22*shield;
    coverR += (1-coverR)*shield*.61;
    upperR += (1-upperR)*shield*.55;
#endif
    // The atlas already accounts for liquid and ice. Keep local extinction
    // independent of water path so these values need no per-ray interpolation.
    // The residual low regime shares the column with the other layers.
    float shallow = (1-smoothstep(.12,.53,deepConv))*(1-shield)
                  *(1-smoothstep(.72,.95,layers.r));
    // Interpolate the horizontal crosswind and both organized fractions.
    // Reconstruct the tangent axis in the moving low frame at each roll.
    [branch] if (w3>.20 && shallow>0) {
        float2 wind = (state.ba-.5)*64;
        float speed = length(wind);
        rows.xy = float2(wind.y,-wind.x)/max(1,speed);
        rows.w = shallow*smoothstep(.20,.57,w3)*smoothstep(2,7,speed);
    }
    // Open rims take a share of the remaining column. Reserve dense
    // decks for the sheet and deep convection for the tower profile.
    float thermal = smoothstep(.38,.62,w2*shallow+.34*bank+.22*pockets);
    rows.z = (1-rows.w)*shallow*smoothstep(.21,.58,w1);
#ifdef ASVC_SOFT_MIX
    // A bank, isolated cumulus and organized clouds share this low layer.
    // Fade weak contributions before sampling their shapes. Open cells
    // and streets share a density field, so preserve their internal ratio.
    float organized = rows.w+rows.z;
    float3 shares = float3((1-thermal)*(1-organized), thermal*(1-organized), organized);
    float3 gate = smoothstep(.06,.15,shares);
    shares *= gate;
    // The largest share is at least a third and passes unchanged.
    float total = shares.x + shares.y + shares.z;
    rows.zw *= gate.z / total;
    shallowWeight = shares.x==0 ? 1 : (shares.y+shares.z)/total;
#else
    shallowWeight = lerp(thermal,1,rows.w+rows.z);
#endif
    return float4(coverR,stableR,baseR,upperR*midSupport);
#else
    earthSample(gn,orbit.y,layers,state);
    float3 q = n*(eye.w/83000);
    float4 field0 = noise3(q);
    float bank = field0.a-.5;
    float pockets = noise3(q.zxy*2.31+.14*(field0.abr-.5)).b-.5;
    // Legacy procedural Earth path (exact original formula)
    float lift = smoothstep(.015,.24,state.y)*smoothstep(.008,.16,layers.a+state.x);
    float stable0 = smoothstep(.30,.91,layers.r+.27*layers.g)*(1-.87*lift);
    float low0 = layers.r;
    float supply0 = low0+low0*(1-low0)*(1.75*bank+.68*pockets);
    float cover0 = smoothstep(.012,.16,low0)*saturate(.13+.62*supply0+.18*stable0);
    float base0 = .07-.14*stable0+.056*bank-.06*lift+.064*stable0*pockets;
    float upper0 = .44+.38*layers.g+.05*bank;
    return float4(cover0,stable0,base0,upper0);
#endif
}
#endif

// Interpolate vertical state at the same weather anchors as coverage.
// Row 0 holds coverage, stability, base and mid coverage. Row 1 carries
// normalized low thickness, sheet affinity, convection and cellular relief.
// Only row 2.w varies, carrying the discrete shallow cloud weight.
// Row 3 carries east/north crosswind and the open-cell and street weights.
typedef float4x4 FlightWeather;
FlightWeather weather(float3 p) {
    float4 profile = 0;
    float shallowWeight = 0;
    float3 n = normalize(p);
#ifdef ASVC_EARTH
    [branch] if (hasWeather()) {
        float4 rows;
        float4 column = earthWeather(n,profile,shallowWeight,rows);
        return FlightWeather(column,profile,float4(0,0,0,shallowWeight),rows);
    }
#endif
    return FlightWeather(weatherAt(n,fronts(n),style.z),profile,float4(0,0,0,0),float4(0,0,0,0));
}

// Storm potential and growth phase are fixed at the cell centre.
// Cache the last visited cell along the ray, including empty tiles.
struct Cell {
    float3 tile;
    float energy;
    float pulse;
    float base;
    float4 seed;
#ifdef ASVC_REPLAY
    float3 shear;
    float2 growth;
    float convective; // Storm density at the last nonempty view sample.
#endif
};

float cellPitch() {
#ifdef ASVC_REPLAY
    return eye.w < 1000000 ? 50000 : 100000;
#else
    return 19500*style.x;
#endif
}

float3 cellOrigin() {
#ifdef ASVC_REPLAY
    // Put the nearest radial slice through the surface at the reference
    // meridian even when the radius is not an integral number of pitches.
    return float3(.5-frac(eye.w/cellPitch()),.20,.13);
#else
    return float3(.39,.62,.12);
#endif
}

Cell emptyCell() {
    Cell cell = (Cell)0;
    cell.tile = 1e8;
    return cell;
}

// Intersect a jittered 3D lattice with the sphere. The entire cell, including
// its downwind anvil, fits within its tile, so no neighbour search is needed.
float convection(float3 p, float h, float fine, inout Cell cell, float cone) {
    if (options.w<=layer.y || abs(p.y)>.99*length(p)) return 0;
    float storm = (options.w-layer.x)/(layer.y-layer.x);
    if (h>=storm) return 0;
    float3 pL = p;
#ifdef ASVC_REPLAY
    pL = flightAdvectLow(p);
#endif
    float3 up = normalize(pL);
    float tiles = eye.w/cellPitch();
    float3 pos = up*tiles;
    float3 origin = cellOrigin();
    float3 tile = floor(pos+origin);
    [branch] if (any(tile!=cell.tile)) {
        cell.tile = tile;
        cell.seed = noise3(tile*.371+.163);
        cell.energy = -1;
    }
    if (cell.energy>=0 && cell.energy<.10) return 0;
    float4 seed = cell.seed;
#ifdef ASVC_REPLAY
    float3 centre = tile+.5-origin+(seed.rga-.5)*.16;
#else
    float3 centre = tile+.5-origin+(seed.rga-.5)*.24;
#endif
    float3 delta = pos-centre;
    float d2 = dot(delta,delta);
    if (d2>=.14) return 0;
    [branch] if (cell.energy<0) {
        cell.energy = 0;
        // Evaluate at the cell centre to avoid splitting the cap on
        // glancing cuts or displacing it as the camera moves.
        float offset = abs(length(centre)-tiles);
        if (offset<.205) {
            float3 trueCentre = centre;
#ifdef ASVC_REPLAY
            trueCentre = flightUnadvectLow(centre);
#endif
            FlightWeather columnWeather = weather(trueCentre);
            float4 localWeather = columnWeather[0];
            cell.base = localWeather.z;
            float potential = smoothstep(.36,.69,localWeather.x)*(1-.96*localWeather.y)*
                (1-smoothstep(.68,.96,abs(normalize(trueCentre).y)))*(1-smoothstep(.115,.205,offset));
            cell.pulse = .5+.5*sin(6*style.z + 18*seed.a);
            cell.energy = saturate(potential*(.42+.8*cell.pulse)+.45*(seed.b-.5)*smoothstep(.05,.30,potential));
#ifdef ASVC_REPLAY
            // A minority of vigorous cores sustain anvils. Keep smaller
            // growing cells around them, even within a saturated system.
            // Independent cell traits. Filtered billow texture channels
            // concentrate around their mean and correlate with placement.
            uint hash = asuint((int)tile.x)*1597334677u ^ asuint((int)tile.y)*3812015801u ^ asuint((int)tile.z)*2246822519u;
            hash = (hash^(hash>>16))*2246822519u;
            cell.growth = float2(hash&65535u,hash>>16)/65535.;
            float vigor = smoothstep(.15,.68,cell.growth.x);
            cell.energy *= lerp(.80,1.08,vigor)*smoothstep(.10,.45,columnWeather[1].z);
            cell.energy = saturate(cell.energy);
            [branch] if (cell.energy>=.10) {
                float3 gn = geographic(normalize(trueCentre));
                float3 ge = normalize(float3(-gn.z,0,gn.x)+float3(0,0,1e-5));
                float4 velocity = replayFlow0.SampleLevel(wrapLinear,geoUV(gn),0)-.5;
                float2 shear = velocity.ba*120-velocity.rg*64;
                float3 direction = ge*shear.x + cross(ge,gn)*shear.y;
                float3 body = direction.x*longitudeZero.xyz + direction.y*northPole.xyz + direction.z*longitudeEast.xyz;
                cell.shear = flightAdvectLow(body)/max(14,length(shear));
            }
#endif
        }
    }
    float energy = cell.energy;
    if (energy<.10) return 0;
    delta -= up*dot(delta,up);
#ifdef ASVC_REPLAY
    // Scale only tangential distances. Enlarging the separation must not
    // stretch the core, turrets and ice fan to the full tile width.
    float footprint = (eye.w < 1000000 ? 23500 : 39000)*lerp(.72,1.34,cell.growth.y);
    delta *= cellPitch()/footprint;
    d2 = dot(delta,delta);
    if (d2>=.169) return 0;
#endif
    float pulse = cell.pulse;
    float mature = smoothstep(.56,.823,energy);
    h -= cell.base;
    float height = min(storm-cell.base,lerp(.38,storm-cell.base,smoothstep(.10,.92,energy)));
#ifdef ASVC_REPLAY
    height *= .76+.24*max(cell.growth.y,1-cell.growth.x);
    // Some deep cells are still congestus. Let their domes rise before
    // they glaciate, instead of flattening all strong updrafts at once.
    mature *= smoothstep(.24,.80,cell.growth.x+.18*pulse);
#endif
    if (height<=0) return 0;
    float z = h/height;
    if (z<=0 || z>=1) return 0;
    // Updrafts gather into turrets around a rising core. Above the
    // inversion, outflow spreads in a shallower downwind sheet.
    float3 wind = cross(float3(0,1,0),up);
#ifdef ASVC_REPLAY
    wind = cell.shear;
#endif
    float3 uv = pL/(16900*style.x)*cloudFrequency()-up*.032*sin(6*style.z);
    float4 shape = noise3(uv);
#ifdef ASVC_REPLAY
    // Broad storms carry larger folds. The tile's footprint is stable
    // through the life cycle, so changing energy cannot slide the noise.
    float3 lobe = uv*lerp(1,.70,cell.growth.y);
    float4 detail = noise3(lobe*2.08+.036*shape.abr);
    float folds = (detail.g-.5)*.061+(detail.r-.5)*.032;
    if (fine>0) {
        float4 tuft = noise3(lobe*7.55+.032*detail.abr);
        folds += fine*((tuft.g-.5)*.021+(tuft.r-.5)*.007);
    }
#else
    float4 detail = noise3(uv*3.61+.038*shape.abr);
    float folds = (detail.g-.5)*.063+(detail.r-.5)*.032;
    if (fine>0) {
        float4 tuft = noise3(uv*11.8+.036*detail.abr);
        // Small lobes gather on protruding, actively rising folds.
        float relief = smoothstep(.22,.72,detail.g+.21*(shape.a-.5));
        folds += fine*((tuft.g-.5)*lerp(.016,.035,relief)+(tuft.r-.5)*.008);
        float4 bead = noise3(uv*38+.045*tuft.abr);
        folds += saturate(fine*2-1)*(bead.g-.5)*lerp(.003,.008,relief);
    }
#endif
    // A mature column loses its smaller protrusions as it feeds
    // the ice outflow. Young towers keep their rounded growing tips.
    float column = mature*smoothstep(.15,.66,z);
#ifdef ASVC_REPLAY
    float edge = (shape.r-.5)*.096+(shape.g-.5)*.081+folds*.70;
    edge *= 1-.40*column*smoothstep(.47,.82,z);
#else
    float edge = (shape.r-.5)*.094+(shape.g-.5)*.068+folds;
    edge = lerp(edge, (shape.a-.5)*.046+(shape.r-.5)*.05+folds*.32,column);
#endif
    float rise = smoothstep(.08,.9,z);
    float3 axis = delta-wind*.022*rise;
#ifdef ASVC_REPLAY
    axis -= wind*(.024+.067*cell.growth.x)*rise*rise;
    // A tilted, elliptical updraft can broaden in a different direction
    // from its downwind ice fan.
    float3 flank = normalize(cross(up,float3(0,1,0)));
    float3 major = normalize(flank+cross(up,flank)*(cell.growth.x*4-2));
    axis += major*dot(axis,major)*lerp(-.21,.39,cell.growth.y);
#endif
    float r = length(axis);
    float width = .071+.040*energy+.081*(1-smoothstep(.14,.60,z));
#ifdef ASVC_REPLAY
    // A shallow spreading root feeds the column from below. Let the
    // ice sheet form the overhang, leaving the updraft narrower.
    width += column*(.018*smoothstep(.47,.82,z)-.003);
    width *= .76+.43*cell.growth.y;
    float root = 1-smoothstep(.06,.27+.12*cell.growth.x,z);
    width += root*(.014+.034*mature+.05*(shape.b-.5));
#else
    width += column*(.091*smoothstep(.47,.82,z)-.027);
#endif
    float dome = .145*smoothstep(.69+.14*mature,1,z);
    float core = width-r+edge-dome;
    float4 buds = noise3((up*tiles+.14*axis)*.93+shape.bra*.037);
    float capHeight = .31+.48*smoothstep(.27,.73,buds.r)+edge-.124*mature;
    float budsWidth = .162+.03*energy-.091*rise;
    float turrets = min(budsWidth-r+edge,(capHeight-z)*.37+folds);
    // Multiple updrafts can break through the flanks. Their tops are
    // rounded independently, well below the more diffuse ice outflow.
    float3 east = normalize(cross(float3(0,1,0),up));
    float3 north = cross(up,east);
    float sa,ca;
    sincos(13*seed.g,sa,ca);
    float2 local = float2(dot(axis,east),dot(axis,north));
#ifdef ASVC_REPLAY
    // Keep the feeders more upright than the sheared core.
    local += .04*rise*rise*mature*float2(dot(wind,east),dot(wind,north))+.026*(shape.gb-.5);
    float skin = (shape.r-.5)*.075+(shape.g-.5)*.053+folds*.69;
#endif
    float2 side = float2(ca,sa);
    [unroll] for (int k=0;k<3;k++) {
        float vigor = seed[k];
        float summit = (.385+.32*vigor+.084*pulse)*(1-.32*mature);
#ifdef ASVC_REPLAY
        summit = min(.96,summit*(.8+.48*seed[k+1])+.19*mature);
#endif
        float girth = (.056+.041*seed[k+1])*(1-.09*mature);
#ifdef ASVC_REPLAY
        // Different feeder strengths break up the threefold symmetry.
        float feeder = frac(cell.growth.x*7.13+cell.growth.y*(k+1)*3.71);
        girth *= lerp(.68,1.16,feeder);
        summit *= lerp(.68,1.07,feeder);
        float reach = lerp(.094,.175+.068*mature,frac(cell.growth.y*4.7+seed[k]*7.1));
        float2 lateral = local-side*(reach*(.88+.22*root)+.014*rise);
        summit = lerp(summit,.38+.41*feeder,mature*.64);
        girth += mature*.009;
        float3 cap = float3(lateral,max(z-summit+.19,0)*girth/.19);
        turrets = max(turrets,girth*(1+.36*root)-length(cap)+skin);
        float turn = .41*(feeder-.5);
        side = normalize(float2(-.5*side.x-.866*side.y,.866*side.x-.5*side.y)+turn*side);
#else
        float2 lateral = local-side*(.107+.090*vigor+.016*rise)*(1-.34*mature);
        float3 cap = float3(lateral,max(z-summit+.17,0)*girth/.17);
        // Keep strong billows attached to the feeder column. The
        // large-scale displacement falls off before it can turn a
        // narrow turret into a stack of disconnected droplets.
        float skin = (edge*.49+folds*.19)*(1-.38*mature);
        turrets = max(turrets,girth-length(cap)+skin);
        side = float2(-.5*side.x-.866*side.y,.866*side.x-.5*side.y);
#endif
    }
    float crisp = smoothstep(.12,.70,pulse*.36+energy*.64)*smoothstep(.02,.31,z);
    crisp *= 1-.45*column;
#ifdef ASVC_REPLAY
    crisp *= .93;
#endif
    float tower = cloudRamp(lerp(-.024,.009,crisp),lerp(.069,.017,crisp),max(core,turrets));
    // A broad skylight probe covers both sides of a narrow boundary.
    if (cone>0) tower = smoothstep(.012-cone,.012+cone,max(core,turrets));
    tower *= (1-mature*smoothstep(.81,.86,z))*(1-.25*column);
    float taper = smoothstep(.015,.12,h)*(1-smoothstep(.96,1,z));
#ifdef ASVC_REPLAY
    taper *= smoothstep(.005,.067,z+.062*(shape.g-.53));
    tower *= 1-.29*crisp;
    float falloff = 1-smoothstep(.095,.169,d2);
#else
    float falloff = 1-smoothstep(.09,.14,d2);
#endif
    float shaft = tower*(1+4.65*crisp*crisp);
#ifdef ASVC_REPLAY
    // No ice before glaciation. Below z=.5 there are no strands, so
    // |fiber|<.31 and |feather|<.82 for UNORM noise. Even the lowest
    // anvil starts above .723-.038-.043-.016-.021-2*.036 = .533.
    [branch] if (mature<=.32 || z<.5)
        return shaft*taper*smoothstep(.10,.38,energy)*falloff;
#endif
    // Keep incipient storms rounded. The cap broadens and shears as
    // the cell matures, and different cells reach different widths.
    float spread = mature*lerp(.71,1,smoothstep(.18,.81,seed.r));
#ifdef ASVC_REPLAY
    spread *= .31+.90*cell.growth.x;
    float3 fan = delta-wind*(.050+.059*spread);
#else
    float3 fan = delta-wind*(.054+.071*spread);
#endif
    fan += north*(shape.b-.5)*.064;
    float outflow = length(fan-.37*wind*dot(fan,wind));
#ifdef ASVC_REPLAY
    float rim = outflow/(.119+.176*spread);
#else
    float rim = outflow/(.126+.159*spread);
#endif
    // The spreading ice has a common upper boundary. Stretch the
    // fine structure downwind and put most relief on the underside.
    float downwind = smoothstep(-.14,.18,dot(fan,wind));
    float3 streak = fan-.64*wind*dot(fan,wind);
    float4 ice = noise3(streak*(2.3*cloudFrequency()) + seed.bra + up*z*(.74*cloudFrequency()));
    // Fray the outflow along the wind. Thin wisps modulate opacity
    // much more than the height of the anvil top.
    float fiber = (detail.a-.5)*.45 + (shape.g-.48)*.16;
    if (fine>0 && z>.53) {
        float4 strands = noise3(streak*(10.3*cloudFrequency())+seed.bra+up*z*(2.9*cloudFrequency())+ice.abr*.32);
        fiber += fine*smoothstep(.53,.68,z)*(strands.r-.5+.31*(strands.g-.48));
    }
    float feather = ice.r-.5+.38*(ice.g-.48)+.37*fiber;
    float fringe = rim-.41*(buds.a-.5)-.44*feather-.23*(shape.b-.5);
    // Near the updraft a compact dome can overshoot the ice plane.
    // Disturb the outer margin much more than the altitude of the lid.
    float domeLift = (1-smoothstep(.01,.105,r))*.025*pulse;
    float lid = .892+.021*(shape.b-.5)+.028*feather+.020*fiber-.006*rim*rim+domeLift;
#ifdef ASVC_REPLAY
    lid += (.016+.052*pulse)*exp(-100*r*r)-.052*(1-cell.growth.y)*rim;
#endif
    float base = .723+.136*smoothstep(.06,.85,rim)+.075*(shape.a-.5)+.052*feather+.051*fiber;
#ifdef ASVC_REPLAY
    base -= .021*mature*(1-smoothstep(.18,.74,rim));
#endif
    float fringeWidth = .044+.106*downwind;
    float edgeIce = 1-cloudRamp(.76-fringeWidth,1+fringeWidth,fringe);
    float fade = .011+.013*downwind+.012*smoothstep(.44,1,fringe);
    float slab = cloudRamp(base-2*fade,base+fade,z)*(1-cloudRamp(lid-fade,lid+.66*fade,z));
    float anvil = edgeIce*slab*lerp(1.15,.265,downwind)*saturate(.74+.81*feather+.56*fiber);
#ifdef ASVC_REPLAY
    // Hold the ice fan back until the rising core actually reaches it.
    anvil *= 1.27*smoothstep(.32,.83,mature);
#endif
    return max(shaft,anvil*mature)*taper*
        smoothstep(.10,.38,energy)*falloff;
}

#ifdef ASVC_SINGLE_CUMULUS
float singleCumulus(float3 p, float depthKm, float fine, float cone);
float3 singleCumulusLight(float3 c, float height, float sky, float tau, float day);
#endif
#ifdef ASVC_REPLAY
// Sample a warped shell of thermal centres in the advected low-level
// frame. Height never changes which root owns the updraft.
float replayCumulus(float3 low, float3 offset, float z, float supply, float fine, float cone, out float relief) {
    relief=0;
    if (z>1.53) return 0;
    float3 normal=normalize(low);
    float3 root=normal*(eye.w/(4560*style.x));
    float4 bank=noise3(root*.035);
    float3 site=root+1.60*(bank.abr-.5)+float3(.42,.14,.65);
    // Nearest of two staggered lattices gives each root a compact
    // neighbourhood without aligning whole rows at the equator.
    float3 d=frac(site)-.5;
    float3 corner=(step(0,d)*2-1)*.5;
    float3 delta=d-step(.75,dot(abs(d),float3(1,1,1)))*corner;
    float3 tile=round(2*(site-delta));
    // Use the world tile for the blue-noise lookup, never the pixel or
    // frame. This sample must agree for view, lighting and shadow rays.
    int3 id=int3(tile);
    float2 rank=blueNoise.Load(int3((id.xy+id.z*int2(3,5))&63,0));
    // Sample a continuous envelope in the advected cumulus frame.
    // Shape and spacing stay fixed as the amount of cloud changes.
    float4 patch=noise3(tile*.012+float3(.36,.19,.71));
    float contour=smoothstep(.27,.69,.60*patch.a+.40*patch.b);
    float fill=smoothstep(.31,.68,supply);
    // Thin whole roots to leave larger openings. Ramp the last few
    // percent so a replay transition never switches an entire puff on.
    float keep=.30*(.57+.43*fill)*(.45+.92*contour)-rank.x;
#ifdef ASVC_SPARSE_CUMULUS
    keep=.18*(.57+.43*fill)*(.45+.92*contour)-rank.x;
#endif
    if (keep<=0) return 0;
    float4 pick=noise3((tile+.5)/128);
    float3 rnd=frac(float3(pick.br,rank.y)*33.17)-.5;
    float3 cell=delta;
    delta+=rnd*.175;
    float plane=dot(normal,delta);
    float vigor=saturate(.44+.97*(pick.a-.5)+.75*(bank.g-.48)+.61*rnd.y);
    float width=frac(pick.g*17.6);
    float radius=.098+.20*fill+.144*width+.071*vigor;
#ifdef ASVC_SPARSE_CUMULUS
    radius*=1.25;
#endif
    radius*=smoothstep(.22,.44,supply+.15*rnd.z)*smoothstep(0,.082,keep);
    float extent=radius*radius-1.26*plane*plane;
    if (extent<.005) return 0;
    float height=(.48+.86*smoothstep(.05,.78,vigor))*smoothstep(.001,.049,extent);
    if (z>height*1.13) return 0;
    float3 along=cross(normal,rnd);
    along*=rsqrt(max(1e-9,dot(along,along)));
    float2 xy=float2(dot(delta,along),dot(delta,cross(normal,along)))*rsqrt(extent);
    float t=z/height;
    float3 a=float3(xy,t);
    a.y+=(.32+1.25*rnd.z)*a.x*a.x*(1-t);
    // Broad folds shape all lobes. Only erode the outer edge at
    // high frequency to avoid scattering detached tufts around it.
    // Scale spatial detail independently of the phase and cell placement.
    float frequency=cumulusNoise.x>0 ? cumulusNoise.x*cumulusNoise.w : 1;
    float3 uv=(low/(16900*style.x)*frequency+offset)*1.28;
    float4 n=noise3(uv);
    float4 m=noise3(uv*2.63+.067*n.bra);
    a+=float3(.40,.41,.19)*(n.abr-.5)+.11*(m.gbr-.5);
    float x=.71*rnd.x;
    float growth=smoothstep(.19,.84,vigor);
    float branch=frac(pick.b*21.7);
    float reach=smoothstep(.14,.76,width);
    float side=x>0 ? -1 : 1;
    // Taper the crown above the shared base. The shoulder varies
    // in height independently of its horizontal displacement.
    a.xy*=1+float2(.26,.32)*smoothstep(.22,.96,t);
    a.xy-=float2(x,.31*rnd.z)*.15*t;
    float3 head=(a-float3(x,.28*rnd.z,.36))*float3(1.31+.30*growth,1.41,1.94);
    float3 arm=(a-float3(side*(.22+.29*branch),.59*rnd.y,.13+.24*reach))*
               float3(1.31+.30*branch,1.58,lerp(4.03,1.97,reach));
    // Grow two smaller lobes on the head. Let the tip emerge
    // further as the thermal strengthens.
    float2 axis=float2(.45*side,1.08*rnd.z);
    float3 tip=(head-float3(axis,.49+.32*growth))*float3(1.52,1.58,1.60);
    float3 bud=(head-float3(-axis,.25+.40*branch))*float3(1.83,1.78,1.88);
    float mass=1-sqrt(min(min(dot(head,head),dot(arm,arm)),
                          min(dot(tip,tip),dot(bud,bud))));
    if (mass<-.35) return 0;
    float4 l=noise3(uv*5.1+.067*m.abr);
    mass+=.53*(m.g-.47)+.33*(m.r-.49)+.39*(l.g-.47)+.17*(l.r-.49);
    [branch] if (fine>0 && abs(mass)<.25) {
        float4 skin=noise3(uv*14.5+.10*l.bra);
        mass+=fine*(.19*(skin.g-.49)+.1*(skin.r-.50)-.015);
    }
    float edge=max(cumulusNoise.y>0 ? cumulusNoise.y*cumulusNoise.z : .065,cone*2);
    // Reuse the lobe depth and folds as a relief proxy for the orbital shell.
    float3 localSun=geographic(flightAdvectLow(sun.xyz));
    float2 lightDir=float2(dot(localSun,along),dot(localSun,cross(normal,along)));
    // Approximate the flank normal with the strongest lobe. Blend the
    // shoulder into the head to avoid a crease where the two overlap.
    float2 face=lerp(arm.xy,head.xy,smoothstep(-.25,.25,dot(arm,arm)-dot(head,head)));
    float facing=dot(face,lightDir);
    relief=saturate(.22+.80*mass+.66*(m.b-.5)+.50*(l.g-.5)+.84*facing);
    // Fade before crossing any square or diagonal cell face.
    float3 dist=abs(cell);
    float border=max(max(dist.x,max(dist.y,dist.z)),dot(dist,float3(2,2,2))/3);
    return (edge>0 ? smoothstep(-edge,edge,mass) : step(0,mass))*smoothstep(.015,.12,z+.065*(n.a-.5))*
        (1-smoothstep(.94,1.13,t))*(1-smoothstep(.409,.50,border))*(1.3+1.6*vigor);
}

// Blend waves anchored at the four corners of a local tetrahedron.
// Applying a spatially varying wind to planet-sized coordinates would
// magnify even tiny changes in direction into large phase jumps.
float streetRoll(float3 site, float3 axis) {
    float3 f=frac(site);
    float3 order=step(f.yzx,f);
    float3 a=min(order,1-order.zxy), b=max(order,1-order.zxy);
    float hi=max(f.x,max(f.y,f.z)), lo=min(f.x,min(f.y,f.z));
    float mid=dot(f,float3(1,1,1))-hi-lo;
    float4 weights=float4(1-hi,hi-mid,mid-lo,lo);
    weights*=weights*(3-2*weights);
    float3 key=float3(.75488,.56984,.43829);
    // Give each anchor its own spacing and phase. Only the distance
    // from that anchor is scaled so changes in local wind stay local.
    float3 tile=floor(site);
    float4 seed=float4(dot(tile,key),dot(tile+a,key),dot(tile+b,key),dot(tile+1,key));
    float4 cycles=3.18+1.64*frac(seed*5.73);
    float4 across=dot(f,axis)-float4(0,dot(a,axis),dot(b,axis),dot(float3(1,1,1),axis));
    float4 phase=seed+cycles*across;
    float4 ridge=abs(frac(phase)-.5)*2;
    return dot(weights,2*ridge*ridge*(3-2*ridge)-1)*rsqrt(dot(weights,weights));
}

// Open cells share cloudy edges between sinking cores. The nearest
// centre belongs to one of two staggered cubic lattices. Its faces
// meet six axial neighbours and eight diagonals. Warp this partition
// in the advected low frame, keeping the rims fixed across height.
float openRim(float3 normal, float3 offset) {
    float3 site=normal*(eye.w/(12100*style.x));
    float4 bank=noise3(rotB(site)*.103+.81);
    float3 f=frac(rotA(site)+1.45*(bank.abr-.5)+1.78*offset+.37)-.5;
    float3 d=abs(f);
    float sum=dot(d,float3(1,1,1));
    float plane=abs(sum-.75)*.57735;
    float face=sum<.75 ? .5-max(d.x,max(d.y,d.z)) : min(d.x,min(d.y,d.z));
    // Thicker updrafts at junctions, softer, rounded corners in the gaps.
    float radius2=dot(d,d)-max(0,sum-.75);
    return .246-2.92*min(plane,face)+1.03*(radius2-.19)+.38*(bank.g-.48);
}

// Use one set of folds for the shallow rolls and open-cell rims.
// In a transition region the wind favours some arcs over others.
float organizedDensity(float3 low, float3 offset, float4 rows, float z, float supply,
                       float fine, float cone, out float relief) {
    relief=0;
    if (z>=1.05 || supply<.035) return 0;
    float3 normal=normalize(low);
    float support=0;
    [branch] if (rows.w>0) {
        float3 site=normal*(eye.w/(22000*style.x))+float3(.32,.48,.67);
        // Reuse the advected weather displacement to bend nearby rows together.
        float3 east=normalize(float3(-normal.z,0,normal.x)+float3(0,0,1e-5));
        float3 axis=east*rows.x+cross(east,normal)*rows.y;
        float roll=streetRoll(site+.20*offset,axis*rsqrt(max(.001,dot(axis,axis))));
        support=.347*roll-.235;
    }
    [branch] if (rows.z>0)
        support=lerp(support,openRim(normal,offset)-.35*(1-smoothstep(.04,.35,supply)),
                     rows.z/(rows.z+rows.w));
    float3 uv=low/(29300*style.x)*cloudFrequency()+offset;
    float4 n=noise3(uv);
    float4 m=noise3(uv*2.65+.065*n.abr);
    float mass=support+.61*(n.a-.5)+.68*(n.r-.5)+.65*(m.g-.48)
              +.69*(supply-.62)-.86*(z-.24)*(z-.24);
    if (mass<-.30) return 0;
    float4 l=noise3(uv*6.35+.075*m.bra);
    mass+=.36*(l.g-.47)+.18*(l.r-.49);
    [branch] if (fine>0 && abs(mass)<.20)
        mass+=fine*.18*(noise3(uv*14.5+.10*l.bra).g-.49);
    relief=saturate(.21+.85*mass+.66*(m.b-.5)+.50*(l.g-.5));
    float edge=max(.085*cloudWidth(),cone*2);
    return (edge>0 ? smoothstep(-edge,edge,mass) : step(0,mass))*smoothstep(.02,.12,z+.07*(n.a-.5))
         *(1-smoothstep(.80,1.05,z))*1.95;
}

// Optional approximation. The default preserves even very faint banks.
float layerMix(float value) {
#ifdef ASVC_BLEND_CUT
    return saturate((value-ASVC_BLEND_CUT)/(1-2*ASVC_BLEND_CUT));
#else
    return saturate(value);
#endif
}

float replayShallow(float3 low, float3 offset, float4 rows, float weight, float z, float supply,
                    float fine, float cone, out float relief) {
    // Only mixed anchors need both evaluations.
    float mix=layerMix((rows.w+rows.z)/max(1e-5,weight));
    float roll=0, rollLight=0;
    [branch] if (mix>0)
        roll=organizedDensity(low,offset,rows,z,supply,fine,cone,rollLight);
    relief=rollLight;
    [branch] if (mix>=1) return roll;
    float cu=replayCumulus(low,offset,z,supply,fine,cone,relief);
    relief=lerp(relief,rollLight,mix);
    return lerp(cu,roll,mix);
}
#endif

// Sample the same advected bank in flight, the low orbital shell and
// its ground shadow. q also carries the phase for fine erosion in flight.
void bankFields(inout float3 q, float3 pL, float h, float4 w, out float4 n,
                out float4 group, out float stem, out float organized, out float quiet) {
    // Pull some of a cumulus crown down into its supporting stem.
    stem = (1-w.y)*smoothstep(.23,.63,w.x);
    float3 main = q + normalize(pL)*(stem*.014*(1-smoothstep(.13,.53,h))-h*w.x*.084);
#ifdef ASVC_REPLAY
    // flightAdvectLow already transports the bank. Keep its initial
    // texture phase so an extra oscillation cannot override calm winds.
    float3 flow = float3(0,1,0);
#else
    float3 flow = float3(sin(style.z*5),cos(style.z*5),sin(style.z*3));
#endif
    q += flow*.031;
    n = noise3(main+.019*flow);
    // Broad, slowly varying air masses organize neighboring lobes.
    // Mix two fixed scales so changing humidity cannot slide the noise
    // coordinates or change their phase over a planet-sized distance.
    group = noise3((main+.019*flow)*.41);
    organized = smoothstep(.23,.78,.47*group.b+.22*w.y+.43*w.x);
    float bankSize = .19+.65*organized;
    n.rg = lerp(n.rg,group.rg,bankSize);
    quiet = organized*smoothstep(.53,.89,w.x);
}

#ifdef ASVC_REPLAY
// Sparse low banks on compact worlds share a smooth supporting
// envelope. Keep their individual billows visible within that envelope.
float brokenBank(float4 w) {
    return weatherScale()==style.x ? (1-smoothstep(.50,.69,w.x))*(1-smoothstep(.22,.46,w.y)) : 0;
}
#endif

float bankMass(float4 w, float4 n, float4 group, float organized, float quiet) {
    float mass = n.r + .36*(n.g-.48) + .66*(w.x-.5) - .506;
    mass += .083*organized*(group.a-.5)+.028*quiet;
    mass += w.y*(.14+.18*(.5-n.r))*smoothstep(.16,.55,w.x);
    return mass;
}

#ifdef ASVC_REPLAY
// The early exits in sampleDensity and the march must include both
// the clamped crown and the largest possible interior lift.
static const float bankHeightLimit = 1.55 + .84;

float bankCrown(float3 q, float3 pL, FlightWeather parcel, float4 n, float4 group) {
    float4 w = parcel[0];
    // Scale relief to the diagnosed thickness.
    float thickness = parcel[1].x;
    float cells = parcel[1].w;
    float reliefScale = 1-.55*parcel[1].y+.55*cells;
    float liftCore = 0;
    // Move the crown independently of the condensation surface.
    float undulation = smoothstep(.42,.89,parcel[1].y)*smoothstep(.50,.86,w.x)
                     *(.71*(group.g-.5)+.32*(n.b-.5));
    // A partly closed bank can already have a smooth sheet interior.
    // Lift broad, unevenly grouped lobes before it reaches full overcast.
    float rolls = smoothstep(.23,.65,parcel[1].y)*smoothstep(.46,.79,w.x);
    [branch] if (rolls>0) {
        // Anchor the whole column at one radius. The eight primary cells
        // per noise tile give ~10 km spacing at Earth scale. Keep the
        // frequency fixed so weather transitions don't move the pattern.
        float3 anchor = q-normalize(pL)*((length(pL)-eye.w)/(16900*style.x)*cloudFrequency());
        float4 peaks = noise3(anchor*.35);
        // Lift the interior on a longer scale than the rolls. Fade out
        // before the exposed edge, preserving the original base and rim.
        float core = smoothstep(.55,.92,w.x)*smoothstep(.46,.82,w.y)
                   * smoothstep(.28,.70,parcel[1].y);
        [branch] if (core>0) {
            float4 broad = noise3(anchor*.105+.038*(peaks.bra-.5));
            float swell = smoothstep(.27,.72,broad.g+.24*(broad.r-.48));
            liftCore = .84*core*smoothstep(.22,.78,swell+.16*(peaks.g-.48));
        }
        float activity = smoothstep(.24,.75,.6*group.b+.4*n.b);
        float lobes = smoothstep(.34,.77,peaks.g+.20*(peaks.r-.5))-.31;
        float rise = (.51+.31*activity)*lobes+.31*(peaks.r-.48)+.24*(n.b-.5);
        // Stretch the secondary billows and bend their paths with the
        // parent lobes. Keep this field fixed through the column too.
        float4 ridge = noise3(anchor*float3(2.38,1.49,2.08)+.20*(peaks.abr-.5));
        float seam = abs(ridge.a-.5+.24*(ridge.r-.5));
        float rib = smoothstep(.27,.68,ridge.g+.16*(ridge.r-.48));
        float groove = 1-smoothstep(.018,.138,seam);
        // Leave quiet pillows between the more sharply broken rolls.
        float rough = smoothstep(.26,.68,.63*peaks.b+.37*group.r);
        float detail = (.29+.44*rough)*(rib-.44-.38*(groove-.31));
        // Short clusters of broad turrets grow out of the connected
        // sheet. Let the smaller billows share one wide shoulder.
        float cluster = smoothstep(.44,.65,peaks.a+.26*(peaks.r-.48));
        float4 puff = noise3(anchor*.93+.096*(peaks.bra-.5));
        float shoulder = smoothstep(.27,.71,puff.g+.19*(puff.r-.48));
        float bud = smoothstep(.33,.78,ridge.g+.24*(puff.b-.5));
        float domes = cluster*(.36+.64*shoulder)*(.49*shoulder+.31*bud);
        // Ease the upper end so strong shoulders retain their relief.
        float relief = .85*rise+detail*(1-.53*cluster)+domes;
        float positive = max(0,relief-.21);
        undulation += rolls*(relief-positive+positive/(1+1.76*positive));
    }
    float crown = thickness*clamp(1+(.72*(group.a-.5)+.55*(n.r-.48))*reliefScale+undulation,.62,1.55);
    crown += thickness*liftCore;
    crown *= 1+.42*cells*smoothstep(.12,.55,parcel[1].z);
    return crown;
}

float bankClosure(FlightWeather parcel, float4 n, float4 group) {
    float4 w = parcel[0];
    float stratus = smoothstep(.67,.87,w.x)*smoothstep(.48,.86,w.y);
    float continuity = smoothstep(.25,.51,group.b+.13*(n.b-.5));
    float interiorSheet = smoothstep(.48,.86,parcel[1].y)*smoothstep(.58,.83,w.x)
                        *smoothstep(.48,.80,w.y);
    return max(stratus*continuity,layer.z*interiorSheet);
}

// Return the retained thickness, crown retreat and upper edge taper.
float3 bankEdge(float3 q, float3 pL, FlightWeather parcel, inout float4 n, float4 group, float organized, float quiet) {
    float4 w = parcel[0];
    // A minor bank already fades with its share of the mixed low layer.
    // Applying the overcast erosion again can erase it and its shadow.
    float sheet = smoothstep(.15,.35,1-layerMix(parcel[2].w));
    // Use the intact bank to keep the new margin out of humid interiors.
    float strength = smoothstep(.38,.78,w.y)*smoothstep(.23,.53,w.x);
    float massBase = bankMass(w,n,group,organized,quiet);
    float margin = sheet*strength*(1-smoothstep(.06,.27,massBase));
    // Trace short forks on selected edges. Keep long clearings open.
    float web = 1-smoothstep(.02,.14,abs(n.a-.5+.22*(group.g-.46)));
    float arm = web*smoothstep(.47,.74,n.b+.11*(group.a-.5));
    float contour = .14*(n.a-.5)+.13*(n.b-.5)+.075*(n.g-.48);
    float variation = margin*(contour+.13*arm-.014);
    n.r += variation;
    // Keep the humid sheet connected. In weaker columns let the
    // shoulder narrow gradually, then feather the outermost fringe.
    float shelter = smoothstep(.60,.84,w.x)*smoothstep(.48,.82,parcel[1].y);
    float rim = margin*(1-smoothstep(.015,.235,massBase+variation));
    float thinning = 1-rim*(.20+.26*(1-shelter));
    // Keep the regional footprint and the condensation surface. Let
    // exposed tops recede into the bank independently of base density.
    float edge = sheet*smoothstep(.32,.73,w.y)*(1-smoothstep(.52,.94,w.x));
    [branch] if (edge>0) {
        float3 anchor = q-normalize(pL)*((length(pL)-eye.w)/(16900*style.x)*cloudFrequency());
        float4 tufts = noise3(anchor*4.7+.18*(n.abr-.5));
        float folds = .72*(tufts.g-.5)+.47*(tufts.r-.48)+.30*(tufts.a-.5);
        float notch = 1-smoothstep(.12,.61,folds+.31);
        float exposure = 1-smoothstep(.41,.83,w.x+.26*(massBase-.20));
        // Erode the tallest part of the boundary while letting isolated
        // crests come through. The same factors drive the orbital column.
        float cut = edge*lerp(.28*exposure,.98,notch);
        // The upper part needs more horizontal support than the base.
        // Let broad lobes hold onto their height in the transition.
        float bevel = edge*(1-smoothstep(.10,.47,massBase+variation+.22*folds));
        return float3(thinning,cut,bevel);
    }
    return float3(thinning,0,0);
}

#endif

float sampleDensity(float3 p, float h, FlightWeather parcel, float fine, inout Cell cell, float cone) {
#ifdef ASVC_SINGLE_CUMULUS
    return singleCumulus(p,parcel[1].x*(layer.y-layer.x)*.001,fine,cone);
#endif
    float4 w = parcel[0];
    if (h>=shellHeight()) return 0;
#ifdef ASVC_REPLAY
    // An anvil from a neighbouring cell cannot seed a clear column.
    if (w.x<=0 && w.w<=.54) return 0;
#endif
    float tower = convection(p,h,fine,cell,cone);
#ifdef ASVC_REPLAY
    tower *= smoothstep(0,.035,w.x);
    cell.convective = tower;
#ifdef ASVC_TOWER_FIXTURE
    // Test harness only. Hide the supporting sheet from view and lighting rays.
    return tower;
#endif
#endif
    bool hasMid = w.w>.54 && h>.65;
    float hLow = h - w.z;
    bool hasLow = hLow>.005 && hLow<1.16 && w.x>=.035;
    // Reject samples outside the full range of possible layer heights
    // before advection and 3D noise. Convection has independent support.
    // Mid noise is UNORM and the thickness never exceeds .195.
    float midCentre = 1.09-.12*w.y;
#ifdef ASVC_REPLAY
    hasMid = hasMid && h<1.431;
#else
    hasMid = hasMid && abs(h-midCentre) < .341;
#endif
#ifdef ASVC_REPLAY
    hasLow = hasLow && hLow < bankHeightLimit*(1+.42*parcel[1].w)*parcel[1].x;
#else
    // moistRate >= 4.6, so moistRate-capRate >= 2+1.3*w.y.
    // The parcel noise is <= 1 and crown amplification is capped at 1.35.
    float maxExcess = lerp(3.62+4.58*smoothstep(.22,.81,w.x),6.49,w.y);
    hasLow = hasLow && hLow*(2+1.3*w.y) < .338*maxExcess;
#endif
    if (!hasMid && !hasLow) return tower;
    float3 up = normalize(p);
    float3 pL = p;
    float3 pM = p;
#ifdef ASVC_REPLAY
    pL = flightAdvectLow(p);
    pM = flightAdvectMid(p);
#endif
    float3 offset = 0;
#ifdef ASVC_EARTH
    if (hasWeather()) offset = earthOffset(up);
#endif
    float3 q = pL / (16900*style.x) * cloudFrequency() + offset;
    if (hasMid) {
        float3 qM = pM / (16900*style.x) * cloudFrequency();
#ifdef ASVC_EARTH
        if (hasWeather()) qM += earthOffset(up);
#endif
        float4 mid = noise3(qM*.64 + float3(.17,.36,.04)+ .06*sin(style.z));
        float level = 1.09+.29*(mid.b-.5)-.12*w.y;
        float thickness = .055+.14*smoothstep(.54,.81,w.w);
#ifdef ASVC_REPLAY
        // Separate broad stratiform openings from surface relief. Displace
        // the crown more than the underside, within the existing mid bounds.
        float sheetMid = smoothstep(.64,.85,w.w);
        float bankMid = noise3(qM*.23+.12*mid.abr).g;
        // Broken altocumulus and stratiform cloud can coexist across
        // one mid-level bank. Vary the height of individual rolls.
        float altocumulus = (1-sheetMid)*smoothstep(.54,.65,w.w)*(.38+.62*parcel[1].w);
        float tufts = noise3(qM*2.7+.19*mid.gba).g-.5;
        level += altocumulus*.078*tufts;
        thickness *= 1-.30*altocumulus;
        float ridge = .57*(mid.b-.5)+.26*(mid.r-.5)+.39*(bankMid-.5);
        // Keep relief inside the mid-layer bounds without clipping peaks.
        float midCap = .99+ridge*rsqrt(1+19*ridge*ridge);
        level = lerp(level,midCap,sheetMid);
        thickness = lerp(thickness,.095+.09*bankMid,sheetMid);
#endif
        float depth = abs(h-level)/thickness;
        float wet = mid.r+.34*(mid.g-.48)+1.6*(w.w-.65)-.48;
#ifdef ASVC_REPLAY
        wet = lerp(wet+.72*tufts*altocumulus,.48+1.45*(bankMid-.5)+.25*(mid.g-.5),sheetMid);
#endif
        if (fine>0 && depth<1) {
            float4 ripples = noise3(qM.zxy*3.2+mid.bra*.13);
#ifdef ASVC_REPLAY
            depth *= 1+sheetMid*(.35*(ripples.g-.5)+.22*(ripples.r-.5))*(1-depth);
#endif
            wet += fine*((ripples.g-.48)*.14+(ripples.r-.5)*.085);
        }
        tower = max(tower,.66*smoothstep(.54,.7,w.w)*cloudRamp(0,.2,wet-.2*depth*depth)
                    *(1-cloudRamp(.55,1,depth))*smoothstep(.65,.79,h));
    }
    if (!hasLow) return tower;
    h = hLow;
#ifdef ASVC_REPLAY
    // In mixed weather fade only the low layer. A peak in one mode
    // must not add extinction to the other mode or dim upper clouds.
    float weight=hasWeather() ? layerMix(parcel[2].w) : 0;
    [branch] if (weight>0) {
        float unusedRelief;
        float cu=replayShallow(geographic(pL),offset,parcel[3],weight,
                                h/parcel[1].x,w.x,fine,cone,unusedRelief);
        tower=max(tower,cu*weight);
        if (weight>=1) return tower;
    }
#endif
    float4 n, group;
    float stem, organized, quiet;
    bankFields(q,pL,h,w,n,group,stem,organized,quiet);
#ifdef ASVC_REPLAY
    float3 bankScale = bankEdge(q,pL,parcel,n,group,organized,quiet);
    float crown = bankCrown(q,pL,parcel,n,group);
#else
    // Approximate neutral buoyancy in the capping layer. A colder
    // saturated parcel cools faster. Stability lowers the environmental
    // lapse rate, so the parcel loses its thermal excess sooner.
    float lcl = layer.x+w.z*(layer.y-layer.x);
    float parcelTemp = 300-42*up.y*up.y-.0098*lcl;
    float moistRate = lerp(8,4.6,smoothstep(245,290,parcelTemp)); // K/km
    // Cold air also has a steeper background lapse rate. Keep polar
    // clouds from collapsing to a film at the condensation level.
    float capRate = lerp(2.6,1.3,w.y)+.83*(moistRate-4.6);
    float excess = lerp(3.62+4.58*smoothstep(.22,.81,w.x),4.56+1.93*n.b,w.y);
    float crown = .25*excess/(moistRate-capRate); // relative to a 4 km profile
    // Stable caps suppress buoyancy. Vary the depth between
    // neighboring parcels to avoid clipping adjacent crowns together.
    crown *= (1-.17*quiet)*clamp(1+.62*(group.a-.5)+.39*(n.r-.48),.58,1.35);
#endif
    crown = min(crown,min(1.16,1.44-w.z));
    // The condensation level rises in dry pockets and varies less
    // beneath stable sheets. Keep the lowest bases inside the profile.
    float dry = smoothstep(.19,.78,.51*n.a+.32*(1-n.g)+.17*(1-w.x));
    float bottom = (.012+.156*dry)*lerp(1,.52,w.y);
#ifdef ASVC_REPLAY
    bottom = min(bottom*.34,.12*crown);
#endif
    if (h>=crown) return tower;
    // Break up the parallel condensation and sheet boundaries. Keep
    // this displacement identical for view, sunlight and shadow rays.
    // Skip the fetch when h is safely above the +-0.05 base-noise band.
    bool needBase = h<bottom+.135 || crown<=bottom+.076;
#ifdef ASVC_EARTH
    float stableE = 0, marginE = 0;
    if (hasWeather()) {
        stableE = smoothstep(.36,.87,w.y);
        marginE = 1-smoothstep(.29,.84,w.x+.37*(group.b-.5)+.29*(n.r-.48));
        if (stableE*marginE>0) needBase = true;
    }
#endif
    [branch] if (needBase) {
        float4 baseNoise = noise3(q.zxy*3.83 + group.abr*.14);
        float perturbation = .066*(baseNoise.g-.5)+.034*(baseNoise.r-.5);
#ifdef ASVC_REPLAY
        perturbation *= min(.5,2*crown);
#endif
        bottom = max(.005,bottom + perturbation);
    }
#ifdef ASVC_EARTH
    if (hasWeather()) {
        // Let dry stratus margins converge towards the middle of the
        // deck. Both the density and shadow paths use these boundaries.
        float span = max(0,crown-bottom);
        bottom += span*.18*stableE*marginE;
        crown -= span*.57*stableE*marginE;
    }
#endif
#ifdef ASVC_REPLAY
    // Fade the parcels that are becoming too thin to sample reliably.
    // Keep the original depth as a strict upper bound.
    float bankDepth = max(0,crown-bottom)*bankScale.x;
    float retreat = bankScale.y;
    float remaining = bankDepth*(1-retreat);
    float fringeOpacity = saturate(remaining/min(.045,max(.001,bankDepth)));
    crown = bottom+max(remaining,min(bankDepth,.045));
#endif
    if (h<=bottom || h>=crown || crown<=bottom+.025) return tower;
#ifdef ASVC_REPLAY
    // Broad humid interiors can use a single vertical density profile.
    // Keep full erosion on broken banks, towers and the edges of openings.
    float solid = bankClosure(parcel,n,group);
    float bankWeight = (1-weight)*bankScale.x*(1-.65*retreat)*fringeOpacity;
    float u = (h-bottom)/(crown-bottom);
    // Retreat progressively up the sides instead of clipping the bank
    // at a common horizontal contour. Keep the bottom quarter connected.
    float upperCut = bankScale.z*smoothstep(.18,.93,u);
    float slab = (1-.79*upperCut)*cloudRamp(0,.14,u)*(1-cloudRamp(.64,1,u))*(.72+.48*group.a);
    [branch] if (solid>=1) return max(tower,slab*bankWeight);
#endif
    float taper = smoothstep(bottom,bottom+.083,h)*(1-smoothstep(crown*lerp(.33,.68,w.y),crown,h));
#ifdef ASVC_REPLAY
    taper = smoothstep(bottom,bottom+min(.083,.28*(crown-bottom)),h)*(1-smoothstep(lerp(bottom,crown,lerp(.33,.68,w.y)),crown,h));
#endif
    float mass = bankMass(w,n,group,organized,quiet);
    mass -= (.11*dry+.034-.034*stem)*(1-smoothstep(.17,.63,h));
    // A shallow, connected bank shares the base of the growing
    // cumulus. Its broad humidity variations keep clear sectors open.
    float moisture = w.x+.13*w.y+.33*(n.b-.5);
    float deck = smoothstep(.63,.86,moisture);
    float body = n.r+.17*(n.g-.5)+.33*(n.b-.5);
    float depth = .104+.204*deck+.12*(body-.5);
#ifdef ASVC_EARTH
    if (hasWeather())
        depth = min(crown,depth*(.78+.42*group.b)+.065*deck*w.y);
#endif
    float sheet = smoothstep(bottom,bottom+.077,h)*(1-smoothstep(depth-.13,depth+.09,h));
    float foundation = body-.70+.41*deck-.93*(1-sheet);
    // Estimate the footprint before height taper. A dense bank can
    // have a thin optical surface even in the middle of the deck.
    float interior = smoothstep(.025,.265,mass)*saturate(.18+.48*w.y+.54*organized);
#ifdef ASVC_REPLAY
    mass -= .39*upperCut;
#endif
    float lobe = mass-(1-taper)*.68-.012*(1-deck);
    float overlap = saturate(1-abs(lobe-foundation)/.09);
    mass = max(lobe,foundation)+.0225*overlap*overlap;
    if (mass < -.14) {
#ifdef ASVC_REPLAY
        return max(tower,solid*slab*bankWeight);
#else
        return tower;
#endif
    }
    // Moist updrafts have a narrow condensation boundary. Vary it across
    // the same bank with a slower field than the individual billows.
    float lift = smoothstep(.14,.51,w.x)*lerp(1,.35,w.y);
    float crownLift = smoothstep(.08,.48,h/crown);
    float bloom = smoothstep(.25,.64,n.a+.24*(n.g-.46));
    float crisp = saturate(1.82*lift*lerp(.44,1,bloom))*lerp(.29,1,crownLift);
    // Preserve gently rolling tops across larger, wetter banks.
    crisp *= 1-.49*quiet;
    float rim = (1-interior)*crownLift*smoothstep(.18,.58,w.x);
    crisp = lerp(crisp,1,.28*rim);
#ifdef ASVC_REPLAY
    // Keep a small amount of sharp detail at the perimeter of broken decks.
    float fray = smoothstep(.44,.81,w.y)*(1-interior);
    crisp = lerp(crisp,.84,.50*fray);
    mass -= .18*upperCut;
#endif
    float support = smoothstep(-.023,.09,mass);
    // Advect the fine scales with the larger lobes, turning each
    // octave away from the axes of the repeating cellular texture.
    float3 flowUV = q + (n.abr-.5)*.019 + (group.abr-.5)*.039;
    float4 folds = noise3(flowUV*2.15 + (n.abr-.5)*lerp(.035,.004,crisp));
    float relief = (folds.g-.49)*(.24+.078*crisp) + (folds.r-.5)*.074;
    // Carry coherent medium-scale folds out to the condensation front.
    relief += .15*(folds.g-.48)*rim;
#ifdef ASVC_REPLAY
    relief += .23*(folds.b-.5)*fray;
#endif
    float calm = interior*(1-.48*smoothstep(.48,.79,folds.b));
    mass += lerp(relief,(folds.r-.5)*.21,calm)*(1-.46*organized);
    // Skip high-frequency erosion when mass is already outside the range
    // where fine detail can move bank/support off 0 or 1. Prevent positive
    // erosion from lifting sub-threshold air into detached micro-crumbs.
    [branch] if (fine>0 && mass>.012 && mass<.29) {
        float3 detailUV = flowUV*9.63 + (folds.abr-.5)*.127;
        float4 edge = noise3(mul(float3x3(.8,-.6,0,.48,.64,-.6,.36,.48,.8),detailUV));
        float erosion = (edge.g-.485)*lerp(.13,.16,crisp) + (edge.r-.5)*.05;
#ifdef ASVC_REPLAY
        // Carve connected folds on the inside of the front. Never let
        // the higher-frequency field seed cloud in previously clear air.
        float carve = smoothstep(.0,.13,.51-edge.g+.38*(.48-edge.r));
        erosion -= brokenBank(w)*.085*carve;
#endif
        // Use smooth turbulence inside the bank. Away from the
        // perimeter the small cellular lobes would read as a lattice.
        erosion = lerp(erosion,(edge.a-.5)*.057,calm);
        [branch] if (fine>.5) {
            float3 beadUV = detailUV.zxy*3.53 + (edge.bra-.5)*.115;
            float4 bead = noise3(beadUV);
            erosion += (fine*2-1)*(bead.g-.50)*lerp(.038,.065,crisp)*(1-calm);
        }
        mass += fine*(min(0,erosion)+max(0,erosion)*smoothstep(.012,.055,mass))*
                (1-.37*organized)*(1-.41*calm);
    }
    // Narrow the density ramp on rising crowns and drier broken banks while
    // keeping humid overcast decks soft, completely independent of camera distance.
    float dryAir = 1-smoothstep(.76,.92,w.x);
    float edgeSharpness = max(crisp,.68*rim);
    float bank = cloudRamp(lerp(lerp(.018,.038,dryAir),.063,edgeSharpness),
                            lerp(lerp(.145,.112,dryAir),.082,edgeSharpness),mass);
    if (cone>0) bank = smoothstep(.075-3*cone,.075+3*cone,mass);
    float cloudMass = bank*(.035+.965*support)*(1+.28*dryAir*(1-crisp*crisp)+5.3*crisp*crisp)*taper*saturate(w.x*3);
#ifdef ASVC_REPLAY
    cloudMass = lerp(cloudMass,slab,solid)*bankWeight;
#endif
    return max(tower,cloudMass);
}

float density(float3 p, float h, FlightWeather w, float fine, inout Cell cell) {
    return sampleDensity(p,h,w,fine,cell,0);
}

float altitude(float3 p) { return (length(p)-eye.w-layer.x)/(layer.y-layer.x); }

// Optical thickness along the light path. Increase sample spacing in the interior.
float2 optical(float3 p, FlightWeather w, Cell cell, float lod, float phase, float jitterWeight, int probes, float matchDirect) {
    // Direct lighting may miss distant shadows at low sun with a short path.
    // The shared light volume always traces the full 15 probes.
    float total=0, remote=0, dist=0, stride=lerp(57,141,lod)*style.x;
    [loop] for (int i=0; i<probes; ++i) {
        // Stagger the long shadow steps across pixels and history. Fixed
        // distances turn smooth cloud boundaries into nested contours.
        float offset = .5 + (frac(phase+i*.618034)-.5)*lerp(.34,.96,smoothstep(40,280,stride/style.x));
        // Moving every probe on a long shadow ray together makes adjacent
        // close-up rays disagree even on smooth walls. Stagger the probes
        // along the ray locally and retain pixel jitter for distant detail.
        offset = lerp(.5+.2*(frac(i*.618034)-.5),offset,jitterWeight);
        float3 q = p + sun.xyz*(dist + stride*offset);
        float h = altitude(q);
        if (h>=shellHeight() && dot(q,sun.xyz)>0) break;
        // A distant bank may have different coverage than the receiver.
        if (i>=3 && (i&1)==1) w = weather(q);
        // Long strides sample a broad patch of cloud. Limit how much a
        // single unresolved tuft can darken the entire light path.
        float rho = density(q,h,w,i<2,cell);
        float unresolved = smoothstep(160,1300,stride/style.x);
        float mass = rho*stride/(1+unresolved*.69*rho*stride*layer.w);
        // Fade the contribution of remote occluders behind a dense
        // foreground lobe before terminating the light ray.
        // Fade the extra volume-only intervals on isolated low banks.
        // A remote shadow appearing after the volume fills otherwise
        // stamps the rotating update grid across an already lit rim.
        if (i>=max(8,effects.z)) mass *= 1-matchDirect;
        remote += mass*smoothstep(550,2500,dist/style.x)*(1-smoothstep(2,5,total*layer.w));
        total += mass;
        if (total*layer.w>5) break;
        dist += stride;
        stride = min(stride*2.18,2400*style.x);
    }
    // The last interval can overshoot the cutoff by several optical
    // depths. Bound the bounce term continuously at the same cutoff.
    return float2(min(5,total*layer.w),remote*layer.w);
}

// Orthographic projection along sunlight. Snap the map centre in
// body space so the ray lattice stays still as the camera translates.
float mapWidth() { return 40000*style.x; }
float localWeight() {
    return 1-smoothstep(.60,1,(length(eye.xyz)-eye.w)/mapWidth());
}

void sunBasis(out float3 x,out float3 y,out float3 origin) {
    float3 axis = abs(sun.y)<.95 ? float3(0,1,0) : float3(1,0,0);
    x = normalize(cross(axis,sun.xyz));
    y = cross(sun.xyz,x);
    origin = normalize(eye.xyz)*eye.w;
    float pitch = mapWidth()/256;
    float2 offset = float2(dot(origin,x),dot(origin,y))/pitch;
    float2 snap = (round(offset)-offset)*pitch;
    origin += x*snap.x + y*snap.y;
}

float2 sunUV(float3 p) {
    float3 x,y,origin;
    sunBasis(x,y,origin);
    return .5+float2(dot(p-origin,x),dot(p-origin,y))/mapWidth();
}

// Cancellation-free upward exit distance to planet-centred sphere eye.w + h.
float sunShellExit(float along, float rMid, float h) {
    float rad = eye.w + h;
    float disc = (rad - rMid) * (rad + rMid);
    return disc > 0 ? along + sqrt(disc) : -1e10;
}

// Monotonic exponential air-mass column along a monotonic-altitude ray segment:
// exact dist below layer.y, saturating smoothly above with scale height 1800 m.
float airSegment(float hA, float hB, float dist) {
    if (dist <= 0) return 0;
    float hRef = layer.y;
    float hLo = min(hA, hB), hHi = max(hA, hB);
    float dh = max(1e-3, hHi - hLo);
    float fLow = hHi <= hRef ? 1 : hLo >= hRef ? 0 : (hRef - hLo) / dh;
    float z0 = max(0, hLo - hRef), dz = max(0, hHi - max(hLo, hRef));
    float u = dz * (1.0 / 1800.0);
    float phi = u < .02 ? 1 - u * (.5 - u / 6.0) : (1 - exp(-u)) / u;
    return dist * (fLow + (1 - fLow) * exp(-z0 * (1.0 / 1800.0)) * phi);
}

// Split grazing chords at closest approach to the planet so limb rays
// integrate the dense lower atmosphere near the tangent instead of under-hazing.
float airColumn(float hA, float hB, float dist, float alongRay, float rMid) {
    if (alongRay > 0 && alongRay < dist) {
        float hMid = max(0.0, rMid - eye.w);
        return airSegment(hA, hMid, alongRay) + airSegment(hMid, hB, dist - alongRay);
    }
    return airSegment(hA, hB, dist);
}

// Store direct sunlight at cloud base and three heights above it.
// Integrate the sunward shell only, using the same cloud-layer bounds and
// optical-depth compression as shadowAt() so shafts match ground footprints.
float4 Transmission(Raster r) : SV_Target {
    float3 x,y,origin;
    sunBasis(x,y,origin);
    float3 p = origin + mapWidth()*(x*(r.uv.x-.5)+y*(r.uv.y-.5));
    float along = -dot(p,sun.xyz);
    float rMid = length(p+sun.xyz*along);
    if (sunShellExit(along,rMid,0) < -1e9) return 1;
    float hBot = max(0.0, layer.x - .20*(layer.y-layer.x));
#ifdef ASVC_REPLAY
    hBot = 0;
#endif
    float start = sunShellExit(along,rMid,hBot);
    float end = sunShellExit(along,rMid,ceiling());
    if (end <= start) return 1;
    float ds = (end-start)/24;
    float4 tau=0;
    Cell cell=emptyCell();
    FlightWeather w=0;
    [loop] for(int i=0;i<24;i++) {
        float3 q = p+sun.xyz*(start+(i+.5)*ds);
        if ((i&3)==0) w=weather(q);
        float h = altitude(q);
        float opticalDepth = density(q,h,w,false,cell)*ds*layer.w;
        // Cumulative depth above the ground and three levels within
        // the bank. Keep the high layers even under an opaque deck.
        float3 fraction = saturate(.5+(h-float3(.48,.87,1.24))*
            (layer.y-layer.x)/max(1,ds*dot(normalize(q),sun.xyz)));
        tau += float4(1,fraction)*opticalDepth/(1+.24*opticalDepth);
    }
    return exp(-tau);
}

float mapWeight(float2 uv) {
    float2 edge=abs(uv-.5);
    return 1-smoothstep(.36,.485,max(edge.x,edge.y));
}

float irradiance(float3 p) {
    // Broad footprint of reflected light on the underside of the deck.
    float2 uv = sunUV(normalize(p)*eye.w);
    float2 d = float2(.023,.017);
    float sky = sunMap.SampleLevel(wrapLinear,uv,0).x*.32;
    sky += .17*(sunMap.SampleLevel(wrapLinear,uv+d,0).x+sunMap.SampleLevel(wrapLinear,uv-d,0).x
              + sunMap.SampleLevel(wrapLinear,uv+float2(-d.y,d.x),0).x
              + sunMap.SampleLevel(wrapLinear,uv+float2(d.y,-d.x),0).x);
    float2 edge = abs(uv-.5);
    return lerp(sky,.5,smoothstep(.36,.47,max(edge.x,edge.y)));
}

// World-space-exact ground shadow integrator: spans [hBot, ceiling()] with
// path-length-adaptive steps (camera-, altitude- and FOV-invariant) and
// solar-penumbra cone softening at low sun so shadows never band, streak or pop.
float shadowAt(float3 p) {
    float elev = dot(normalize(p),sun.xyz);
    if (elev<=0 || altitude(p)>shellHeight()) return 0;
    float along = -dot(p,sun.xyz);
    float rMid = length(p+sun.xyz*along);
    float span = layer.y-layer.x;
    float hBot = max(0.0, layer.x - .20*span);
#ifdef ASVC_REPLAY
    hBot = 0;
#endif
    float hTop = min(ceiling(), layer.y + .22*span);
    float tBot = max(0.0, sunShellExit(along,rMid,hBot));
    float tTop = max(tBot, sunShellExit(along,rMid,hTop));
    float tCeil = max(tTop, sunShellExit(along,rMid,ceiling()));
    if (tCeil <= tBot) return 0;
    int lowN = style.y>=128 ? 48 : clamp((int)ceil((tTop-tBot)/(560*style.x)), 10, 22);
    int hiN = (tCeil>tTop+100 && options.w>layer.y) ? (style.y>=128 ? 12 : 4) : 0;
    int totalN = lowN + hiN;
    float dsLow = (tTop-tBot)/lowN;
    float dsHi = hiN>0 ? (tCeil-tTop)/hiN : 0;
    float aaCone = style.y>=128 ? 0 : smoothstep(450,2200,dsLow/style.x)*.045;
    Cell cell = emptyCell();
    float ta = tBot;
#ifdef ASVC_SOFT_MIX
    // Anchor the first and last samples, not the empty space outside
    // the sampled interval. A distant blend can otherwise revive a bank.
    ta += .5*dsLow;
#endif
    float tb = ta;
    FlightWeather wa = weather(p+sun.xyz*ta), wb = wa;
#ifdef ASVC_REPLAY
    // The replay low deck can be only 220 m deep. Insert probes over
    // its height range instead of increasing the entire column budget.
    float base = layer.x + wa[0].z*span;
    float deckDepth = wa[1].x*span;
    float start = clamp(sunShellExit(along,rMid,base),tBot,tTop);
    float end = clamp(sunShellExit(along,rMid,base+1.6*deckDepth),start,tTop);
    float width = (end-start)/dsLow;
    // Insert one whole weather group so later anchors stay in phase.
    // Collapse the extra intervals at the ray origin when the deck
    // is already well sampled or the receiver is above it.
    int extra = width>0 && width<5 ? 4 : 0;
    float first = (start-tBot)/dsLow;
    float focus = smoothstep(0,.25,width)*(1-smoothstep(3,5,width));
    first *= focus;
    width *= focus;
    float scale = extra/max(.001,width+extra);
    lowN += extra;
    totalN += extra;
    float left = tBot;
#endif
    float tau = 0;
    [loop] for (int i=0;i<totalN;i++) {
        bool inLow = i < lowN;
        float ds = inLow ? dsLow : dsHi;
        float dist = inLow ? (tBot + (i+.5)*dsLow) : (tTop + (i-lowN+.5)*dsHi);
#ifdef ASVC_REPLAY
        if (extra>0 && inLow) {
            // Compress the interval edges within the deck. Outside it
            // the original step length and phase are unchanged.
            float edge = i+1-clamp((i+1-first)*scale,0.0,(float)extra);
            float right = tBot+edge*dsLow;
            ds = max(0,right-left);
            dist = .5*(left+right);
            left = right;
        }
#endif
        if ((i&3)==0) {
            float nextI = min(i+4, totalN);
#ifdef ASVC_SOFT_MIX
            nextI -= .5;
#endif
#ifdef ASVC_REPLAY
            if (extra>0 && nextI<=lowN)
                nextI -= clamp((nextI-first)*scale,0.0,(float)extra);
#endif
            float nextT = nextI<=lowN ? (tBot + nextI*dsLow) : (tTop + (nextI-lowN)*dsHi);
            // Above both decks only convection remains. It samples weather
            // independently at its tile centre. The sun ray ascends monotonically.
            if (nextT > tb && altitude(p+sun.xyz*dist)<1.45) {
                ta = tb; wa = wb;
                tb = nextT; wb = weather(p+sun.xyz*tb);
            }
        }
        float3 q = p + sun.xyz*dist;
        FlightWeather w = lerp(wa,wb,saturate((dist-ta)/max(1.0,tb-ta)));
        // Physical solar-disk penumbra grows with distance along the sun ray,
        // plus step-spacing softening at low sun to prevent discrete shadow bands.
        float cone = clamp(.022 + dist*(.0000032/style.x) + (inLow ? aaCone : 0), .022, .11);
        float rho = sampleDensity(q,altitude(q),w,0,cell,cone);
        float opt = rho*ds*layer.w;
        tau += opt/(1+.24*opt);
        if (tau > 4.2) break;
    }
    return sun.w*smoothstep(0,.22,elev)*(1-exp(-tau));
}

// Bake one radial-altitude slice of the local tangent-space lighting volume.
// Horizontal UVs span the tangent plane around the anchor and Z spans
// [0, ceiling], keeping flat cloud decks aligned with slices everywhere on
// the sphere while storing optical() sun path (RG), sky cover (B) and
// ground-bounce transmittance (A) in RGBA16F.
float4 LightSlice(Raster r) : SV_Target {
    float x = (r.uv.x - .5) * lightEast.w;
    float y = (r.uv.y - .5) * lightEast.w;
    float alt = (lightInfo.x + .5) * lightInfo.y * lightNorth.w;
    float R = eye.w + alt;
    float z = sqrt(max(1.0, R*R - x*x - y*y));
    float3 p = lightEast.xyz * x + lightNorth.xyz * y + lightUp.xyz * z;
    FlightWeather w = weather(p);
    Cell cell = emptyCell();
    // Integer voxel hash avoids float32 sin() precision loss at Earth radius.
    uint3 v = uint3(uint2(r.pos.xy), uint(lightInfo.x));
    uint hv = v.x*1597334677u ^ v.y*3812015801u ^ v.z*2246822519u;
    hv = (hv ^ (hv >> 16)) * 2246822519u;
    hv = (hv ^ (hv >> 13)) * 3266489917u;
    float phase = (hv >> 8) / 16777216.0;
    float matchDirect = 0;
#ifdef ASVC_REPLAY
    float sunHeight = dot(p / R,sun.xyz);
    float grazingSun = smoothstep(-.04,.04,sunHeight)*(1-smoothstep(.15,.30,sunHeight));
    matchDirect = brokenBank(w[0])*grazingSun*(1-smoothstep(.60,.90,altitude(p)));
#endif
    float2 path = optical(p, w, cell, orbit.x, phase, .3, 15, matchDirect);
    float cover = 0;
    float openUnder = 1;
    [branch] if (path.x > .10) {
        float3 up = p / R;
        float elev = dot(up, sun.xyz);
        float3 side = sun.xyz - up * elev;
        float3 a = p + (up*310 + side*170) * style.x * (.45 + 1.1*phase);
        float3 b = p + (up*1130 - side*370) * style.x * (.61 + .78*frac(phase + .5));
        float nearCover = sampleDensity(a, altitude(a), w, false, cell, .028);
        float farCover = sampleDensity(b, altitude(b), w, false, cell, .065);
        cover = 1 - exp(-.235*nearCover - .165*farCover);
        float h = (alt - layer.x) / (layer.y - layer.x);
        [branch] if (effects.y > 0 && elev > 0 && h > 0 && h < .69) {
            float3 below = p - up * min(540*style.x, h*(layer.y-layer.x));
            openUnder = exp(-.91 * density(below, altitude(below), w, false, cell));
        }
    }
    // Store sun-path and remote-occluder transmittances so trilinear filtering
    // across 250 m cloud boundaries preserves sunlit edges without washing out
    // shadowed wall crevices. path.y enters radiance linearly via exp(-path.y).
    return float4(exp(-.65*path.x), exp(-path.y), cover, openUnder);
}

float3 lighting(float3 p, float h, FlightWeather w, float mu, float distance, float geomDist, Cell cell, float sunPhase, float towerWeight) {
    float elev = dot(normalize(p),sun.xyz);
    float day = smoothstep(-.105,.10,elev);
    float warm = 1-smoothstep(.045,.30,elev);
    float3 sunlight = lerp(float3(1.14,.99,.81),float3(1.83,1.01,.124),warm);
    float3 ambient = lerp(float3(.085,.197,.37),float3(.20,.465,.83),smoothstep(-.1,1.20,h));
    float fade = 0;
    float4 cached = float4(1,1,0,1);
    if (lightInfo.w > 0 && lightEast.w > 0) {
        float3 rel = p - lightUp.xyz * eye.w;
        float2 uv = float2(dot(rel, lightEast.xyz), dot(rel, lightNorth.xyz)) / lightEast.w + .5;
        float edge = max(abs(uv.x - .5), abs(uv.y - .5));
        // Close hits keep the procedural march: a 250 m horizontal voxel is too
        // coarse to carry the local shadow gradient across a nearby bank.
        fade = (1 - smoothstep(.40,.49,edge)) * smoothstep(2500,5000,geomDist)
             * step(0, dot(p, lightUp.xyz));
        if (fade > 0) {
            float alt = length(p) - eye.w;
            float wz = clamp(alt / lightNorth.w, .5 * lightInfo.y, 1 - .5 * lightInfo.y);
            cached = lightVolume.SampleLevel(wrapLinear, float3(uv, wz), 0);
        }
    }
    float2 path = -log(max(cached.rg, 1e-4)) * float2(1.0/.65, 1);
    [branch] if (fade < 1) {
        // Broad, steep storm walls expose phase noise in the light march.
        float jitter = lerp(.3,.09,towerWeight)*smoothstep(1500,5500,geomDist/style.x);
        int probes = effects.z > 0 ? int(effects.z) : 8;
#if defined(ASVC_REPLAY) && defined(ASVC_DISTANT_SUN)
        // The screenshot budget exceeds the configurable flight range.
        if (probes<=15 && geomDist>36000*style.x) probes=min(probes,ASVC_DISTANT_SUN);
#endif
        float2 direct = optical(p,w,cell,orbit.x,sunPhase,jitter,probes,0);
        float2 blendT = lerp(exp(-direct * float2(.65, 1)), cached.rg, fade);
        path = -log(max(blendT, 1e-4)) * float2(1.0/.65, 1);
    }
    float tau = path.x;
    float cast = 1-exp(-path.y);
    // A high storm shadows even opaque parts of the lower bank where
    // the local light march stops before reaching the obstruction.
    float shelter = 0;
    if (temporal.z>0 && h<1.24) {
        float2 uv = sunUV(p);
        float3 direct = sunMap.SampleLevel(wrapLinear,uv,0).yzw;
        float t = lerp(direct.x,direct.y,smoothstep(.04,.44,h));
        t = lerp(t,direct.z,smoothstep(.44,.85,h));
        shelter = (1-t)*mapWeight(uv)*localWeight()*(1-smoothstep(1.04,1.24,h));
    }
    float edge = 1.0 / (1.04 - .98*mu);
    float phase = .72 + .16*mu*mu + .16*edge;
    float rim = saturate(.5+.5*mu);
    // Local optical depth also attenuates skylight in dense cores.
    float core = 1-exp(-2.6*tau);
    ambient *= lerp(.78,.34,core)*lerp(float3(1,1,1),float3(.29,.37,.60),warm);
    // Broader scattering lobes fill shadowed edges without carrying the
    // intense forward peak through the entire bank.
    float bounce = .39*exp(-.64*tau) + .18*exp(-.17*tau);
    // A narrow lobe of light escapes from the sun-facing surface
    // while the thicker interior receives predominantly diffuse light.
    float silver = 1.04*rim*rim*exp(-4.3*tau)*(1-.8*warm);
    float scattering = 1.28*phase*exp(-1.78*tau) + bounce + silver + warm*.47*exp(-.68*tau);
    // Thick walls occlude the sky more than the dilute wisps at their edges.
    float sky = .98;
    // Shade recesses under overhangs even on the side facing away from the sun.
    if (tau>.25 && distance<45000*style.x) {
        float cover = cached.b;
        [branch] if (fade < 1) {
            float3 up = normalize(p);
            float3 side = sun.xyz-up*elev;
            // Integrate the skylight across a range of heights instead of
            // stamping two translated copies of the boundary on the underside.
            float3 a = p+(up*310+side*170)*style.x*(.45+1.1*sunPhase);
            float3 b = p+(up*1130-side*370)*style.x*(.61+.78*frac(sunPhase+.5));
            float nearCover = sampleDensity(a,altitude(a),w,false,cell,.028);
            float farCover = sampleDensity(b,altitude(b),w,false,cell,.065);
            cover = lerp(1-exp(-.235*nearCover-.165*farCover), cached.b, fade);
        }
        sky *= lerp(1,1.37-.82*cover,smoothstep(.25,2,tau)*(1-smoothstep(24000,45000,distance/style.x)));
    }
    // Light scattered inside the local lobe can escape from its sides.
    // A separate bank in the light path also dims that broad source.
    float3 c = ambient*sky*(1-.28*cast) + sunlight*scattering*(.34+.38*saturate(2*elev))*(1-.64*cast);
    c += float3(.087,.070,.048)*smoothstep(.14,.95,h)*exp(-.36*tau)*(1-warm);
#ifdef ASVC_SINGLE_CUMULUS
    c = singleCumulusLight(c,length(p)-eye.w,sky,tau,day);
#endif
#if defined(ASVC_REPLAY) && !defined(ASVC_SINGLE_CUMULUS)
    // Soft daylight scattered back out of shallow thermals. Keep the
    // direct beam, cloud transmission and ground shadows intact.
    float rise=(h-w[0].z)/max(.01,w[1].x);
    float cu=(hasWeather() ? saturate(w[2].w) : 0)*smoothstep(-.03,.07,rise)*(1-smoothstep(1.08,1.51,rise));
    float sideLight=lerp(.14,1,smoothstep(.04,.47,rise));
    float indirect=cu*sideLight*(1-warm)*smoothstep(.21,2.3,tau);
    c+=float3(.29,.30,.33)*indirect*(1-smoothstep(.40,.95,c.g))*saturate(.57+.43*sky-.61*cast);
    // Diffuse light escapes through the sides and the thin ice sheet.
    // Apply only to the part of the visible segment fed by the updraft.
    float wall = smoothstep(.02,.71,h-w[0].z);
    float stormFill = towerWeight*(1-warm)*smoothstep(.15,1.7,tau)*(1-smoothstep(.40,.93,c.g));
    c += float3(.19,.19,.21)*stormFill*lerp(.20,1,wall)*saturate(.24+.76*sky-.38*cast);
#endif
    // Diffuse return from a mixed land/ocean surface. Exposed bases
    // see the ground, while intervening cloud absorbs the return path.
    if (effects.y>0 && elev>0 && h>0 && h<.69 && tau>.14) {
        float openUnder = cached.a;
        [branch] if (fade < 1) {
            float3 below = p-normalize(p)*min(540*style.x,h*(layer.y-layer.x));
            float under = density(below,altitude(below),w,false,cell);
            openUnder = lerp(exp(-.91*under), cached.a, fade);
        }
        float open = openUnder*(1-smoothstep(.15,.69,h));
        float lit = .19+.81*irradiance(p);
        float3 albedo = float3(.116,.151,.187);
        c += effects.y*localWeight()*albedo*sunlight*lit*open*sqrt(elev)*smoothstep(.14,1,tau);
    }
    // Shadowed banks receive a broader, cooler distribution of
    // skylight. Their local contrast falls under an opaque anvil.
    float3 fill = float3(.055,.12,.215)*lerp(.31,1,smoothstep(.0,.5,elev));
    float shade = shelter*smoothstep(.05,.27,elev);
    c = lerp(c,fill*(.52+.48*sky),shade*.58);
#if defined(ASVC_REPLAY) && !defined(ASVC_SINGLE_CUMULUS) && !defined(ASVC_EARTH_PROFILE)
    // Stock Kerbin banks often sit below the ground-return cutoff. In
    // optically thick shadows, vary diffuse exposure with the advected
    // condensation surface and the smaller billows underneath it.
    [branch] if (eye.w==600000 && hasWeather() && h<.24 && tau>1 && elev>.045 && geomDist<32000) {
        float3 low=flightAdvectLow(p);
        float3 q=low/(16900*style.x)*cloudFrequency()+earthOffset(normalize(p));
        float4 n,group;
        float stem,organized,quiet;
        bankFields(q,low,h-w[0].z,w[0],n,group,stem,organized,quiet);
        float4 baseNoise=noise3(q.zxy*3.83+group.abr*.14);
        float4 billow=noise3(q*9.63+(baseNoise.abr-.5)*.127);
        float relief=1.45*(.49-baseNoise.g)+2.1*(billow.g-.48)+.66*(billow.r-.5);
        float base=(1-smoothstep(.015,.24,h))*smoothstep(1,4,tau);
        float wrap=base*(1-warm)*(1-smoothstep(16000,32000,geomDist));
        c+=float3(.067,.078,.091)*wrap*clamp(relief,-.41,.59)*saturate(1.25*sky-.35-.48*cast);
    }
#endif
    c = lerp(float3(.002,.004,.009),c,day);
    // Low sun scatters through a longer column of air. Let warm light
    // reach the distant banks while keeping nearby shadows blue.
    float air = 1-exp(-distance*(1+warm*.25)/64000);
    float3 horizon = lerp(float3(.29,.44,.68),float3(.295,.17,.08),warm*.93);
#if defined(ASVC_REPLAY) && defined(ASVC_HORIZON_AIR)
    // Offscreen trial. Use the integrated air column, never eye range alone.
    // Leave nearby shadows, the night side and the scene haze pass alone.
    float veil = day*smoothstep(20000,80000,distance);
    air = lerp(air, (1-exp(-distance*(1+warm*.25)/48000))*(.94/.84), veil);
    horizon = lerp(horizon,float3(.41,.52,.66),.45*veil*(1-warm));
#endif
    // Keep a cooler, darker air column in front of shaded banks.
    horizon *= 1-.33*max(shade,core*cast)*smoothstep(8000,36000,distance);
    return lerp(c, horizon*day + .004, air*.84);
}

float3 display(float3 c) {
    // Soft shoulder keeps detail in sunlit crowns.
    c = min(c,.66) + .34*(1-exp(-max(c-.66,0)*2.94));
    return (options.y<.5 && target.w<.5) ? pow(max(c,0),1/2.2) : c;
}

float iceMask(float3 n, float3 curled) {
#ifdef ASVC_EARTH
    [branch] if (hasWeather()) {
        float3 gn = geographic(n);
        float ice = earthColumn(gn,orbit.y).a;
#ifdef ASVC_REPLAY
        [branch] if (orbit.w>0 && ice>0) {
            // Sample the same advected filaments as orbit. Dense ice
            // retains a continuous veil, thin cirrus breaks into ribbons.
            float regional = regionMask(gn,2);
            float wisps = replayVert.SampleLevel(wrapLinear,geoUV(gn),0).a;
            float detail = replayAtlasRaw(gn,900,2).b;
            float contrast = (.38+.62*wisps)*(1-.75*smoothstep(.50,.85,regional));
            float opacity = saturate(ice*(1+contrast*1.4*(detail-regional)));
            ice = opacity*layerPresence(regional);
        }
#endif
        return ice;
    }
#endif
    float3 q = curled*(eye.w/(380000*weatherScale()))*cloudFrequency();
    float4 curl = noise3(q+.12);
    q += (curl.rba-.5)*.12;
    float mask = cloudRamp(.49,.83,noise3(q).b);
    // Break up latitude-aligned streaks and fade the nearly edge-on sheet.
    q += .065*(noise3(n*(eye.w/(91000*style.x))*cloudFrequency()).arb-.5);
    q.y *= 1.9;
    float streak = noise3(q*3.1).a*.68 + noise3(q*9.7).r*.32;
    return mask*cloudRamp(.31,.79,streak)*.42;
}

// Thin ice veil above the liquid layer. Elongate across lines of latitude.
float4 cirrus(float3 p,float3 d,float surface,float above,out float t) {
    float2 ice = crossings(p,d,eye.w+iceHeight());
    t = ice.x>0 ? ice.x : ice.y;
    if (t<=0 || t>=surface) return 0;
    float3 n = normalize(p+d*t);
    float a = iceMask(n,fronts(n))*lerp(smoothstep(.075,.34,abs(dot(n,d))),1,above)
              *lerp(exp(-t/120000),1,above);
    float e = dot(n,sun.xyz);
    float3 c = lerp(float3(1,.32,.14),float3(.85,.92,1),smoothstep(-.08,.29,e));
    return float4(display(c*smoothstep(-.15,.07,e)+.003)*a,a);
}

#ifdef ASVC_REPLAY
// Same optical profiles and solar/indirect tables as the CPU reference.
// Distances in this pass are km. Rows concentrate near the geometric limb,
// columns near the solar disc. Texel centres avoid wrap at both extremes.
Texture2D<float4> skyOptics : register(t27);
Texture2D<float4> flightSky : register(t28);
Texture3D<float> cloudTransmission : register(t29);
static const float2 skySteps = float2(64,192);

// Finite path to the cloud. Match FlightAtmosphere::cloudTransmissionAt
// and sample texel centres so wrapLinear never crosses the table boundary.
float cloudAirTransmission(float height, float3 p, float3 d, float range) {
    float endHeight = max(0,length(p+d*range)-eye.w);
    [branch] if (height<16000 && endHeight<=16000 && range<=800000) {
        float3 q = float3(sqrt(max(0,float2(height,endHeight))/16000),range/800000);
        return cloudTransmission.SampleLevel(wrapLinear,(q*31+.5)/32,0);
    }
    // Beyond the table, approximate the same column with Simpson's rule.
    float3 h = max(0,float3(height,length(p+d*(range*.5))-eye.w,endHeight));
    float dust = 1-smoothstep(14000,16000,height);
    float scale = lerp(horizonSettings.w,1,smoothstep(4000,9500,height));
    float3 sigma = exp(-h/8000)*.00001356 + exp(-h/1200)*(.00000444*dust);
    return exp(-scale*range*dot(sigma,float3(1,4,1))/6);
}

float horizonCos(float radius, float r) {
    return -sqrt(saturate((r-radius)*(r+radius)/(r*r)));
}

// Sample the two grids prepared by FlightAtmosphere for this planet.
// Direct transmission includes the visible fraction of the solar disc
// exactly once. Diffuse skylight persists after the disc sets.
void skyIrradiance(float hKm, float e, float tangent, out float3 direct, out float3 ambient) {
    float a = sqrt(saturate(hKm/80));
    float b = sqrt(saturate((e-tangent)/(1-tangent)));
    float visible = smoothstep(-.004675,.004675,e-tangent);
    direct = visible*skyOptics.SampleLevel(wrapLinear,
        (float2(128*b,64*a)+.5)/float2(129,90),0).rgb;
    ambient = skyOptics.SampleLevel(wrapLinear,
        (float2(24*(1+sign(e)*sqrt(saturate(abs(e)))),65+24*a)+.5)/float2(129,90),0).rgb;
}

float4 SkyView(Raster pixel) : SV_Target {
    float2 uv = (pixel.pos.xy-.5)/skySteps;
    float R = eye.w*.001, origin = length(eye.xyz)*.001;
    float horizon = horizonCos(R,origin);
    float f = 2*uv.y-1;
    float mu = horizon+f*f*((f<0 ? -1 : 1)-horizon);
    float cosine = 1-2*uv.x*uv.x;
    float sunUp = dot(normalize(eye.xyz),sun.xyz);
    float closest = -origin*mu;
    float miss2 = origin*origin*(1-mu*mu);
    float chord = sqrt(max(0,(R+80)*(R+80)-miss2));
    float begin = max(0,closest-chord);
    float end = f<0 ? closest-sqrt(max(0,R*R-miss2)) : closest+chord;
    float ds = max(0,end-begin)/48;
    float pr = 3*(1+cosine*cosine)/(16*3.14159265);
    float pm = .36/(4*3.14159265*pow(max(.04,1.64-1.6*cosine),1.5));
    float3 wave = float3(.680,.550,.440);
    float3 rayleigh = .00124062/(wave*wave*wave*wave);
    float3 ozone = float3(1.209,3.5,.1582)*(.00001*300*2.687/15);
    float3 trans = 1, L = 0;
    [loop] for (int i=0;i<48 && ds>0;i++) {
        float t = begin+(i+.5)*ds;
        float r = sqrt(miss2+(t-closest)*(t-closest));
        float h = max(0,r-R);
        float e = clamp((origin*sunUp+t*cosine)/r,-1,1);
        float3 direct, ambient;
        skyIrradiance(h,e,horizonCos(R,r),direct,ambient);
        float3 gas = exp(-h/8)*rayleigh;
        float dust = exp(-h/1.2)*(.005328/1.2);
        float3 extinction = gas+dust+saturate(1-abs(h-25)/15)*ozone;
        float3 source = direct*(gas*pr+dust*.9*pm)+ambient*(gas+dust*.9);
        float3 tr = exp(-extinction*ds);
        L += trans*source*(1-tr)/max(1e-9,extinction);
        trans *= tr;
    }
    // The game supplies the surface and sun. Store in-scatter only.
    return float4(1-exp(-16*L),1-trans.g);
}

float4 skyAlong(float3 d, float mu, float horizon) {
    float v = mu-horizon;
    float row = .5+.5*sign(v)*sqrt(saturate(v/((v<0 ? -1 : 1)-horizon)));
    float col = sqrt(saturate(.5-.5*dot(d,sun.xyz)));
    float4 s = flightSky.SampleLevel(wrapLinear,(float2(col,row)*skySteps+.5)/(skySteps+1),0);
    if (options.y<.5 && target.w<.5) s.rgb = pow(max(0,s.rgb),1/2.2);
    return s;
}
#endif

// Once a cloud cell becomes subpixel, integrate the coverage distribution
// over its projected footprint. Keep the same weather coordinates and sun.
float4 distantDeck(float3 p,float3 d,float footprint) {
    float3 n = normalize(p);
    float e = dot(n,sun.xyz);
    float path = 1/max(.16,abs(dot(n,d)));
#ifdef ASVC_EARTH
    [branch] if (hasWeather() && isReplay()) {
        // Sample the exact replay atlas so distant horizon flight clouds match Orbit() seamlessly
        // without pulling replaySampleLEO's micro-detail loop into March().
        float3 gn = geographic(n);
        float foot = max(footprint, 900.0);
        float4 atl = replayAtlasRaw(gn, foot, 0);
        atl.g = replayAtlasRaw(gn, foot, 1).g;
        atl.b = replayAtlasRaw(gn, foot, 2).b;
        atl.r *= layerPresence(regionMask(gn,0));
        atl.g *= layerPresence(regionMask(gn,1));
        atl.b *= layerPresence(regionMask(gn,2));
        float opacity = saturate(1.0 - (1.0 - atl.r) * (1.0 - atl.g) * (1.0 - atl.b * .72));
        float3 tint = lerp(float3(1,.36,.15),float3(1,.985,.975),smoothstep(-.06,.24,e));
        float3 c = tint*(.18+.86*pow(saturate(e),.72))*(.84+.18*atl.a);
        // Physical aerial perspective is applied once after the handoff.
        c = lerp(c,float3(.31,.56,.89),.46*smoothstep(1,6,path)*(1-horizonSettings.y));
        c = c*smoothstep(-.065,.085,e)+.00035;
        return float4(display(c)*opacity,opacity);
    }
#endif
    float3 a = normalize(cross(n,abs(n.y)<.9 ? float3(0,1,0) : float3(1,0,0)));
    float3 b = cross(n,a);
    float3 q = fronts(n)*(eye.w/(88000*weatherScale()))*cloudFrequency();
    // Break up stretched bands with detail in the unwarped body frame.
    float4 broken = noise3(n*(eye.w/(72000*style.x))*cloudFrequency());
    q += (broken.abr-.5)*.09;
    float gaps = (broken.r-.5)*.45 + (broken.g-.5)*.40;
    float4 w = weather(p)[0];
    float sum = 0;
    [unroll] for(int i=0;i<9;i++) {
        float3 x = q + (a*(i%3-1) + b*(i/3-1))*min(.04,footprint/260000);
        float4 fold = noise3(x);
        float grain = noise3(x*3.75 + fold.bga*.19).r;
        float fieldValue = w.x + .10*w.y*smoothstep(.16,.55,w.x) + gaps + .43*(fold.b-.5) + .23*(fold.r-.5) + .25*(grain-.5);
        sum += cloudRamp(.235,.85,fieldValue);
    }
    float coverage = sum/9;
    float tau = coverage*coverage*layer.w*(layer.y-layer.x)*.34;
    float opacity = (1-exp(-tau*path)) * (.60+.32*coverage);
    float3 tint = lerp(float3(1,.34,.14),float3(1,.97,.96),smoothstep(-.08,.26,e));
    float3 c = tint*(.25+.73*saturate(1.55*e))*(.60+.42*coverage);
    c = lerp(c,float3(.31,.56,.89),.48*smoothstep(1,6,path));
    c = c*smoothstep(-.065,.085,e)+.00035;
    return float4(display(c)*opacity,opacity);
}

// Use the identical distance mapping for weather anchors and density.
float rayFraction(float index, float count, float shift, float bias, float nearWeight,
                  float warp, float anchor, float nearRate) {
    if (index>=count) return 1;
    float u = saturate((index+shift)/count);
    u += warp*u*(1-u);
    float original = lerp(u,u*u*lerp(1,u,nearWeight),bias);

    // Stabilize the nearest lighting intervals. Thin replay decks show
    // contours if neighboring rays keep sampling at the same distances.
    float fade = smoothstep(5,16,index);
#ifdef ASVC_REPLAY
    if (hasWeather()) fade = smoothstep(0,6,index);
#endif
    float x = lerp(index/count,u,fade);
    float local = x*lerp(nearRate,1,x*x*x);
    return lerp(original,local,anchor);
}

// Integrate single scattering in the air below the bank. Project
// each sample along the sun, including blockers outside the camera.
float4 shafts(float3 p,float3 d,float2 inner,float surface) {
    float start = max(0,inner.x);
    float end = min(min(surface,inner.y),mapWidth()*.48);
    float e = dot(normalize(p),sun.xyz);
    if (effects.x<=0 || end<=start || e<=0 || layer.w==0) return 0;
    float mu = dot(d,sun.xyz);
    float forward = 1/(1+14*(1-mu));
    float ds = (end-start)/24;
    float2 uv = sunUV(p+d*start);
    float2 delta = (sunUV(p+d*end)-uv)/24;
    float sum=0, lit=0;
    [loop] for(int i=0;i<24;i++) {
        float2 q = uv+delta*(i+.5);
        float weight = mapWeight(q)*exp(-(start+ds*(i+.5))/11500);
        lit += weight*sunMap.SampleLevel(wrapLinear,q,0).x;
        sum += weight;
    }
    float a = effects.x*smoothstep(.015,.16,e)*(.21+.91*forward)
            * (1-exp(-ds*sum/7200));
    float3 tint = lerp(float3(1,.49,.16),float3(1,.94,.81),smoothstep(.065,.48,e));
    // Composite the sunlit and shaded parts separately. Tone mapping
    // their average would brighten even small breaks in deep shadow.
    float fraction = saturate(lit/max(.001,sum));
    float3 shade = display(float3(.04,.075,.142));
    float3 direct = display(tint*(.78+.84*forward));
    return float4(lerp(shade,direct,fraction)*a,a);
}

struct Result { float4 light : SV_Target0; float4 guide : SV_Target1; };
// Cache two minutes of the moving weather field. RG store humidity and
// stability for procedural banks or low and middle fractions on Earth.
// B contains combined coverage and A contains the ice veil.
float4 BakeWeather(Raster r) : SV_Target {
#ifdef ASVC_EARTH
    // Bake seamless, unlit masks once. Each integer combination of u
    // and v closes across both boundaries, including the displacements.
    if (hasWeather() && orbit.z<0) {
        float2 q = r.uv*float2(2,1);
        float4 flow = noise3(float3(q,.37));
        float3 p = float3(2*q.x+q.y,2*q.y-q.x,q.x+2*q.y)+.16*(flow.abr-.5);
        float4 bank = noise3(p);
        float4 rolls = noise3(float3(3*q.x-q.y,7*q.y+q.x,3*q.y)+.22*(flow.bra-.5));
        float4 cell = noise3(float3(5*q.x-3*q.y,5*q.y+2*q.x,4*q.x+q.y)+.16*(bank.bra-.5));
        float4 fine = noise3(float3(13*q.x+4*q.y,12*q.y-5*q.x,7*q.y-q.x)+.11*(cell.abr-.5));
        float4 veil = noise3(float3(q.x+q.y,11*q.y-2*q.x,3*q.y)+.26*(flow.abr-.5)+.09*(bank.bra-.5));
        float low = .56*(bank.r-.48)+.78*(cell.r-.48)+.42*(cell.g-.48)+.21*(fine.g-.48);
        float mid = .66*(bank.b-.5)+.67*(rolls.r-.48)+.36*(cell.a-.5)+.15*(fine.r-.48);
        float ice = .81*(veil.a-.5)+.59*(rolls.b-.5)+.35*(flow.b-.5);
        float top = .48*low+.55*(bank.a-.5)+.33*(cell.g-.48);
        return saturate(.5+float4(low,mid,ice,top));
    }
#endif
    // Two overlapping Lambert equal-area disks avoid polar streaks.
    // Leave room around each equator for filtering across the join.
    float2 local = float2(frac(r.uv.x*2),r.pos.y/orbit.w);
#ifdef ASVC_REPLAY
    // Reproduce the exact texel centres of the normal 8192x4096 bake.
    if (orbit.z==2) {
        float2 origin = r.uv.x<.5 ? oldEye.xy : oldEye.zw-float2(4096,0);
        local = (origin+float2(frac(r.pos.x/256)*256,r.pos.y))/4096;
    }
#endif
    float2 v = (local-.5)/.46;
    float y = 1-dot(v,v);
    if (y<-.18) return 0;
    float2 xz = v*sqrt(1+y);
    float3 n = float3(xz.x,r.uv.x<.5 ? y : -y,xz.y);
#ifdef ASVC_EARTH
    // Disk coordinates are already geographic. A strip always uses one
    // exact minute, independently of the frame that happens to bake it.
    [branch] if (hasWeather()) {
        [branch] if (isReplay()) {
            // Bake the 8192x4096 aperiodic 3-layer global cloud atlas into dual Lambert hemispheres!
            return bakeReplayAtlas(n);
        }
        float4 column = earthColumn(n,orbit.z);
        // Vary the third coordinate as well as the tangent plane.
        // Near a principal axis a flat noise slice repeats every 137 km.
        float3 m = oblique(n);
        float3 bend = noise3(n.yzx*(eye.w/1327000)).abr-.5;
        float4 pattern = noise3(m*(eye.w/426000)+.86*bend);
        float4 flow = noise3(oblique(m.zxy)*(eye.w/153000)+1.49*bend.yzx+.17*(pattern.abr-.5));
        column.b = saturate(column.b+column.b*(1-column.b)*dot(flow.ba-.5,float2(1.37,.94)));
        column.a *= .95+.53*(pattern.b-.5)+.37*(flow.a-.5);
        return column;
    }
#endif
    float3 curled = frontsAt(n,orbit.z);
    float4 w = weatherAt(n,curled,orbit.z);
    float3 q = curled*(eye.w/(88000*weatherScale()))*cloudFrequency();
    float4 broken = noise3(n*(eye.w/(72000*style.x))*cloudFrequency());
    q += (broken.abr-.5)*.09;
    float4 fold = noise3(q);
    float grain = noise3(q*3.75+fold.bga*.19).r;
    float mass = w.x+.10*w.y*smoothstep(.16,.55,w.x)
               + dot(broken.rg-.5,float2(.45,.40))
               + dot(fold.br-.5,float2(.43,.23))+.25*(grain-.5);
    return float4(w.xy,cloudRamp(.235,.85,mass),iceMask(n,curled));
}

float4 hemisphere(float3 n,float pole,float mip) {
    float2 uv = float2(.5-.25*pole,.5)+n.xz*float2(.23,.46)*rsqrt(1+pole*n.y);
    return lerp(weatherA.SampleLevel(wrapLinear,uv,mip),
                weatherB.SampleLevel(wrapLinear,uv,mip),orbit.y);
}

float4 atlas(float3 n,float footprint) {
#ifdef ASVC_EARTH
    [branch] if (hasWeather()) {
        n = geographic(n);
        [branch] if (orbit.w==0) return earthColumn(n,orbit.y);
    }
#endif
    // Cap the coarsest mip so the filter stays within the overlap.
    float mip = clamp(log2(max(1,footprint*500*orbit.w/eye.w)),0,5+log2(orbit.w));
    float pole = n.y>=0 ? 1 : -1;
    float4 w = hemisphere(n,pole,mip);
    [branch] if (abs(n.y)<.04)
        w = lerp(hemisphere(n,-pole,mip),w,smoothstep(-.04,.04,abs(n.y)));
    return w;
}

#ifdef ASVC_EARTH
// Filter the detail in metres per pixel. Blend three projections to
// avoid seams near the equator, poles and geographic longitude wrap.
float4 earthTile(float3 p,float3 weights,float pitch) {
    // Reject sub-cell fragments in the masks before opacity and
    // lighting. Keep the same spatial filter for sun and camera rays.
    p *= cloudFrequency();
    float mip = max(.35,log2(max(.001,pitch*cloudFrequency()*512)));
    float2 aspect = float2(.5,1);
    return orbitalDetail.SampleLevel(wrapLinear,p.yz*aspect,mip)*weights.x
         + orbitalDetail.SampleLevel(wrapLinear,p.zx*aspect,mip)*weights.y
         + orbitalDetail.SampleLevel(wrapLinear,p.xy*aspect,mip)*weights.z - .5;
}

float4 formations(float3 n,float footprint) {
    float3 m = oblique(n);
    // Smooth regional displacement stays independent of the repeating
    // masks. Limit its gradient so it cannot fold a bank into streaks.
    float3 bend = sin(n.zxy*71+m.yzx*24)+.42*sin(m.zxy*157);
    float4 large = earthTile(m*(eye.w/1015200)+.033*bend,m*m,footprint/1015200);
    float3 k = oblique(m.zxy);
    float4 small = earthTile(k*(eye.w/457650)+.061*bend.yzx,k*k,footprint/457650);
    return 1.08*large+.72*small;
}

float2 earthBank(float3 n,float4 w,float footprint,float farWeight,float mid) {
    float4 mask = formations(geographic(n),footprint);
    // Sample each fraction at its own curved intersection. Share the
    // regional residual without creating clouds in an absent layer.
    float fraction = lerp(w.r,w.g,mid);
    float combined = max(w.r,w.g)+.65*min(w.r,w.g)*(1-max(w.r,w.g));
    float base = saturate(fraction+(w.b-combined)*fraction/max(.001,combined));
    float pattern = lerp(mask.r,mask.g,mid);
    float contrast = .075*base+1.97*base*(1-base);
    float mass = base+contrast*pattern;
    float nearCover = cloudRamp(.17,.85,mass);
    float coverage = lerp(nearCover,saturate(mass),farWeight);
    // Suppress faint detached flecks without widening dense edges.
    coverage *= smoothstep(.025,.21,coverage);
    float roughness = .86-.24*mid+.38*mask.b;
    float top = .17+.42*base+roughness*(.40*pattern+.56*lerp(mask.a,mask.g,mid));
    top *= .38+.62*smoothstep(.02,.68,coverage);
    return float2(coverage,saturate(top));
}
#endif

// Return opacity control and relative cloud top separately. Saturated
// overcast can still have considerable height variation.
float2 bankProfile(float3 n,float footprint,float farWeight,float mid) {
    float4 w = atlas(n,footprint);
#ifdef ASVC_EARTH
    [branch] if (hasWeather()) return earthBank(n,w,footprint,farWeight,mid);
#endif
    [branch] if (farWeight>=1) return w.bb;
    float3 flow = float3(sin(style.z*5),cos(style.z*5),sin(style.z*3));
    float3 q = n*((eye.w+lerp(layer.x,layer.y,.33))/(16900*style.x)*cloudFrequency()-.028*w.x)+.019*flow;
    // Break the repeating 3D tile on the broad, nearly planar centre
    // of the globe. Keep the low-orbit camera aligned with flight.
    float regional = smoothstep(450,1900,footprint/style.x);
    float3 bend = noise3(n.zxy*(eye.w/(143000*style.x))).abr-.5;
    q += regional*(1.9*bend+.32*sin(n.yzx*183+n.zxy*69));
    float4 group = noise3(q*.41);
    float4 lobe = noise3(q);
    float organized = smoothstep(.23,.78,.47*group.b+.22*w.y+.43*w.x);
    // Suppress the smallest lobes first as their projected size
    // approaches one pixel. Broad groups survive the full-disc view.
    float unresolved = smoothstep(1300,4500,footprint/style.x);
    float2 detail = lerp(lobe.rg,group.rg,lerp(.19+.65*organized,1,unresolved));
    float mass = detail.r+.36*(detail.g-.48)+.66*(w.x-.5)-.506
               + w.y*(.14+.18*(.5-detail.r))*smoothstep(.16,.55,w.x);
    float4 fold = noise3((q+(group.abr-.5)*.039+(lobe.abr-.5)*.019)*2.15);
    mass += .21*(fold.g-.49)*(1-smoothstep(260,1250,footprint/style.x));
    float coverage = cloudRamp(-.12,.22,mass)*smoothstep(.04,.28,w.x);
    return lerp(coverage,w.b,lerp(.32*regional,1,farWeight)).xx;
}

float surfaceDistance(float3 p,float3 d,float z,out float ground) {
    ground = crossings(p,d,eye.w).x;
    float surface = z/max(.01,dot(look.xyz,d));
    // Scaled atmosphere meshes can write depth outside the solid surface.
    // At low orbit a radius-only tolerance could swallow the camera's
    // entire depth range, including nearby vessels in scaled space.
    float tolerance = min(.3*ground,min(eye.w*.15,150000));
    if (look.w>0 && ground>0 && ground<1e9 && surface>ground-tolerance) surface=ground;
    if (ground>0) surface=min(ground,surface);
    return surface;
}

float surfaceDistance(float3 p,float3 d,float z) {
    float ground;
    return surfaceDistance(p,d,z,ground);
}

// After baking, orbit.z selects the grid for both parts of the blend.
// A fast lens change uses alternating columns, preserving vertical samples
// across the horizon. The same layout drives the trace and its reconstruction.
int2 updatePitch() {
    return orbit.z==2.5 ? int2(2,1) : int2(orbit.zz);
}

int2 updateOffset(int stride) {
    if (orbit.z==2.5) return int2(int(temporal.y)&1,0);
    int phase = int(temporal.y) % (stride*stride);
    if (stride==4) {
        // Each run of four samples covers all quadrants.
        int2 quad = int2(phase&1,(phase^(phase>>1))&1);
        int2 sub = int2((phase>>2)&1,(phase>>3)&1);
        return quad*2+(sub^quad.yx);
    }
    int y = phase/stride;
    return int2((phase+y)%stride,stride==3 ? (phase+2*y)%3 : y);
}

#ifdef ASVC_REPLAY
// Resolve the low layer in the same geographic frame as flight while
// individual thermals still span several display pixels. Project the
// view or shadow ray from the orbital shell onto the live cloud layer.
float3 orbitalLow(float3 n, float3 dir, float shell, float footprint, float detail) {
    float incidence = dot(n,dir);
    float blend = detail * (1-smoothstep(700,2000,footprint/style.x))
                * smoothstep(.08,.30,abs(incidence));
    [branch] if (blend<=0) return 0;
    float closed = replaySem.SampleLevel(wrapLinear,geoUV(geographic(n)),0).r;
    FlightWeather w = weather(n);
    float thermal = layerMix(w[2].w);
    float deck = (1-thermal)*smoothstep(.35,.75,closed)*(1-smoothstep(.12,.53,w[1].z));
    float resolved = thermal+deck;
    [branch] if (resolved<=0) return 0;
    // Project to the broad part of each column without a second march.
    float depth = w[1].x*(layer.y-layer.x);
    float alt = layer.x+w[0].z*(layer.y-layer.x)+.32*depth;
    float3 pos = n*(eye.w+shell)+dir*((alt-shell)/incidence);
    float3 advected = flightAdvectLow(pos);
    float3 offset = earthOffset(normalize(pos));
    float relief = 0, rho = 0;
    [branch] if (thermal>0) {
        float filterWidth = min(.34,footprint/(3400*style.x));
        rho = replayShallow(geographic(advected),offset,w[3],thermal,.32,w[0].x,0,filterWidth,relief);
    }
    float opacity = 1-exp(-rho*layer.w*depth*.66);
    [branch] if (deck>0) {
        // The sheet lives in the body frame. Use the flight slab in
        // humid interiors and the erodible bank along its dry margins.
        float3 q = advected/(16900*style.x)*cloudFrequency()+offset;
        float4 lobe, group;
        float stem, organized, quiet;
        bankFields(q,advected,.32*w[1].x,w[0],lobe,group,stem,organized,quiet);
        float3 bankScale = bankEdge(q,advected,w,lobe,group,organized,quiet);
        float solid = bankClosure(w,lobe,group);
        float mass = bankMass(w[0],lobe,group,organized,quiet);
        float column = lerp(cloudRamp(.06,.25,mass),.72+.48*group.a,solid);
        float height = bankCrown(q,advected,w,lobe,group)/max(.001,w[1].x);
        // Use the same narrowing of the stable sheet as the march
        // (.18 from below and .57 from above).
        float margin = 1-smoothstep(.29,.84,w[0].x+.37*(group.b-.5)+.29*(lobe.r-.48));
        float narrowing = 1-.75*smoothstep(.36,.87,w[0].y)*margin;
        float retreat = bankScale.y;
        column *= (1-.29*bankScale.z)*narrowing*bankScale.x*bankScale.x*(1-retreat)*(1-.65*retreat);
        float tau = column*height*layer.w*depth*.65*smoothstep(.04,.27,w[0].x);
        opacity = lerp(opacity,1-exp(-tau),deck/resolved);
        relief = lerp(relief,saturate(.81+.43*(height-1)),deck/resolved);
    }
    return float3(opacity,blend*resolved,relief);
}
#endif

// The map shows the tops of decks below the camera. An exit from a
// containing shell would project its far side across the sky.
float orbitHit(float2 hit) {
    return (look.w==1 || hit.x>0) ? hit.x : hit.y;
}

Result Orbit(Raster r) {
    if (orbit.z>1) {
        int2 stride = updatePitch();
        float2 size = ceil(target.xy/options.x);
        r.pos.xy = min(int2(r.pos.xy)*stride+updateOffset(stride.x),int2(size)-1)+.5;
        r.uv = r.pos.xy/size;
    }
    Result o = (Result)0;
    float3 p = eye.xyz, d = rayAt(r.uv);
    float z = sceneZ(int2(r.uv*target.xy));
    o.guide.x=z;
    float span = layer.y-layer.x;
    float midHeight = layer.x+1.04*span;
    // Leave room for relief above the highest shell.
    float replayHigh = replayShells.z > 0 ? replayShells.z : 22000.0;
    float2 upper = crossings(p, d, eye.w + max(iceHeight(), replayHigh + 2000.0));
    if (upper.y<=0) return o;
    float height = length(p)-eye.w;
    if (look.w==1 && height<=0) return o;
    float groundHit;
    float surface = surfaceDistance(p,d,z,groundHit);
    // A map depth sample may be atmosphere. Only cast onto a forward
    // planet hit, never the intersection behind an upward-facing camera.
    bool receiver = surface>0 && surface<1e8 && (look.w!=1 || (groundHit>0 && groundHit<1e9));
    // Base the cheap representation on the display pixel. A change
    // of internal resolution must not switch the underlying weather.
    float pixel = 2*length(dy.xyz)/target.y;
    // Keep formation detail while the globe fills most of the view.
    // Project the tangent cone, including zoom, in units of frame height.
    float ratio = height/eye.w;
    float diameter = rsqrt(max(1e-6,ratio*(2+ratio)))/max(.001,length(dy.xyz));
    float farWeight = 1-smoothstep(.40,.82,diameter);
    int decks = 1;
#ifdef ASVC_EARTH
    if (hasWeather()) decks = 2;
#endif
    // Composite the three replay shells back to front with parallax,
    // heightfield shadows, inter-layer shadows and altitude-dependent sunlight.
#ifdef ASVC_REPLAY
    [branch] if (hasWeather()) {
        // Fade across the whole frame as the planet recedes. A cutoff
        // based solely on local pixel size carves a circle out of the atlas.
        float detail = smoothstep(1.45,3.55,diameter);
        float hLow = replayShells.x;
        float hMid = replayShells.y;
        float hHigh = replayHigh;
        // Kerbin's 9.15 km shell coincides with flight cirrus. The raw atlas
        // fills gaps with opaque ice. Keep flight opacity for the 40-70 km
        // handoff, then restore orbital detail gradually as the camera recedes.
        float flightIce = look.w==0 && eye.w==600000 ? 1-smoothstep(70000,160000,height) : 0;
        float3 sunGeo = geographic(sun.xyz);
        float muRay = dot(d, sun.xyz);

        // The three geometric shells and their lighting share the same
        // configured altitudes. Keep relief within each layer's neighbours.
        float lowGap = hMid-hLow, highGap = hHigh-hMid;
        [loop] for (int sh = 0; sh < 3; sh++) {
            float hShell = sh == 0 ? hLow : (sh == 1 ? hMid : hHigh);
            float2 hitS = crossings(p, d, eye.w + hShell);
            float tS = orbitHit(hitS);
            if (tS > 0 && tS < surface) {
                float3 nS = normalize(p + d * tS);
                float eS = dot(nS, sun.xyz);
                float pathS = 1.0 / max(.16, abs(dot(nS, d)));
                float grazingS = 1.0 - smoothstep(.055, .20, abs(dot(nS, d)));
                float footS = tS * pixel * lerp(sqrt(pathS), pathS * .85, smoothstep(1.8, 5.5, pathS));
                float4 chW = sh == 0 ? float4(.22, 0, 0, .78) : (sh == 1 ? float4(0, .24, 0, .76) : float4(0, 0, .16, .84));
                float reference = sh == 0 ? 3000.0 : (sh == 1 ? 11500.0 : 22000.0);
                float deckScale = hShell / reference;
                float dispKm = (sh == 0 ? 3.6 : (sh == 1 ? 7.0 : 11.5)) * deckScale;
                float3 gnS;
                float4 sS = replayPOM(geographic(nS), nS, d, footS, dispKm, chW, sh, gnS);
                float limbFade = smoothstep(.02, .12, abs(dot(nS, d)));
                float rawA = sh == 0 ? sS.r : (sh == 1 ? sS.g : sS.b);
                rawA *= layerPresence(regionMask(gnS,sh));
                float resolved = 0, lowRelief = 0;
#ifdef ASVC_REPLAY
                [branch] if (sh==0 && detail>0) {
                    float3 low = orbitalLow(nS,d,hLow,footS,detail);
                    resolved = low.y;
                    lowRelief = low.z;
                    rawA = lerp(rawA,low.x,low.y);
                }
#endif
                [branch] if (sh==2 && flightIce>0)
                    rawA = lerp(rawA,iceMask(nS,fronts(nS)),flightIce);
                float aS;
                if (sh < 2) {
                    float boostK = sh == 0 ? 1.25 : 1.24;
                    float grazCut = sh == 0 ? .40 : .38;
                    aS = saturate(rawA * lerp(1.0, boostK, saturate((pathS - 1.0) * .20))) * limbFade;
                    aS *= 1.0 - grazCut * grazingS * (1.0 - smoothstep(.2, .8, sS.a));
                } else {
                    aS = saturate(rawA * lerp(1.0, .86, grazingS)) * limbFade;
                }
                if (aS > .003) {
                    float reliefW = sh == 2 ? smoothstep(.14, .62, sS.a) : 1.0-resolved;
                    float edgeLo = sh == 0 ? .18 : .22;
                    float edgeHi = sh == 0 ? .62 : .68;
                    float edgeClean = smoothstep(edgeLo, edgeHi, aS);
                    float slopeS = 0, selfSh = 0;
                    // The atlas relief belongs to a different cloud footprint.
                    float h0 = lerp(dot(sS, chW),lowRelief,resolved);
                    float gap = sh==0 ? lowGap : sh==1 ? min(lowGap,highGap) : highGap;
                    float relief = min(.12*hShell,.25*gap)*(2*saturate(h0)-1);
                    float hKm = (hShell+relief)*.001;
                    float dayBright = smoothstep(.08,.34,eS);
                    float3 sunCol = 1, skyFill = float3(.28,.39,.55);
                    [branch] if (eS<.30) {
                        float3 direct, ambient;
                        float tangent = horizonCos(eye.w,eye.w+hShell+relief);
                        skyIrradiance(hKm,eS,tangent,direct,ambient);
                        // Preserve the renderer's white daylight at about
                        // 3.4 air masses. Balance at the same cloud altitude.
                        float3 white, unused;
                        skyIrradiance(hKm,.30,tangent,white,unused);
                        sunCol = saturate(direct/max(white,1e-4));
                        // Convert mean sky radiance to diffuse irradiance.
                        skyFill = lerp(3.141593*ambient,skyFill,smoothstep(0,.30,eS));
                    }
                    if (sunCol.r > .001 && reliefW > .02) {
                        float relLo = sh == 0 ? 3400.0 : (sh == 1 ? 4800.0 : 6800.0);
                        float relHi = sh == 0 ? 5200.0 : (sh == 1 ? 8000.0 : 10800.0);
                        float footHi = sh == 0 ? 3200.0 : (sh == 1 ? 3400.0 : 3600.0);
                        float reliefM = lerp(relLo, relHi, smoothstep(sh == 2 ? 550.0 : 500.0, footHi, footS));
                        replayReliefLight(gnS, sunGeo, eS, footS, reliefM * deckScale, chW, sh, grazingS, slopeS, selfSh);
                        slopeS = (slopeS >= 0 ? slopeS : slopeS * edgeClean) * reliefW;
                        selfSh *= reliefW * edgeClean;
                    }
                    // Smoothly faded true parallax shadows cast by higher shells onto lower shells
                    float overheadShadow = 0;
                    if (sh < 2 && sunCol.r > .001) {
                        float shGuard = sh == 0 ? -.06 : -.08;
                        if (eS > shGuard) {
                            float shFade = sh == 0 ? smoothstep(-.05, .01, eS) : smoothstep(-.07, -.01, eS);
                            float3 hitPos = nS * (eye.w + hShell);
                            float trH = crossings(hitPos, sun.xyz, eye.w + hHigh).y;
                            float3 highN = normalize(hitPos + sun.xyz * trH);
                            float4 shH = replayAtlasRaw(geographic(highN), max(footS, trH * .0093), 2);
                            [branch] if (flightIce>0)
                                shH.b = lerp(shH.b,iceMask(highN,fronts(highN)),flightIce);
                            if (sh == 0) {
                                float trM = crossings(hitPos, sun.xyz, eye.w + hMid).y;
                                float4 shM = replayAtlasRaw(geographic(normalize(hitPos + sun.xyz * trM)), max(footS, trM * .0093), 1);
                                overheadShadow = saturate(shM.g * .64 + shH.b * (.34 + .34 * smoothstep(.35, .85, shH.a))) * shFade;
                            } else {
                                overheadShadow = saturate(shH.b * (.32 + .40 * smoothstep(.35, .85, shH.a))) * shFade;
                            }
                        }
                    }

                    float twi = 1.0 - smoothstep(.02, .22, eS);
                    float diskMix = smoothstep(4500.0, 12000.0, footS);
                    float cosIncHCoef = sh == 0 ? .032 : (sh == 1 ? .038 : .044);
                    float cosInc = saturate(eS + twi * (.46 * max(0.0, slopeS) + cosIncHCoef * h0));
                    float sunBase = sh == 2 ? .14 : .13;
                    float sunLo = sh == 0 ? .60 : (sh == 1 ? .62 : .64);
                    float sunHi = sh == 0 ? .66 : (sh == 1 ? .67 : .68);
                    float sunIrr = sunBase + lerp(sunLo, sunHi, diskMix) * pow(cosInc, .54);
                    float mieFwd = 1.0 + .36 * pow(saturate(muRay), 3.0) * twi;
                    float selfDay = lerp(sh == 0 ? .52 : .54, sh == 0 ? .48 : .50, diskMix);
                    float overDay = lerp(sh == 0 ? .55 : .56, sh == 0 ? .52 : .54, diskMix);
                    float totalSh = sh < 2
                        ? saturate(max(selfSh * lerp(.88, selfDay, dayBright), overheadShadow * lerp(.88, overDay, dayBright)))
                        : selfSh * lerp(.88, lerp(.52, .50, diskMix), dayBright);
                    float opMask = smoothstep(.20, .70, aS);
                    float reliefTone = lerp(lerp(.90, .58 + .52 * h0, opMask), .68 + .34 * h0, diskMix);
                    float directVis = saturate((.94 + lerp(1.42, lerp(1.18, 1.02, diskMix), dayBright) * slopeS) * (1.0 - totalSh * lerp(.90, lerp(.53, .52, diskMix), dayBright)));
                    skyFill *= lerp(.88,.66+.34*h0,opMask);
                    float3 cS = skyFill * (.36 + .34 * (1.0 - directVis))
                              + sunCol * sunIrr * mieFwd * reliefTone * lerp(.12, 1.24, directVis);
                    cS = lerp(skyFill * .42 + sunCol * sunIrr * float3(.84, .90, .97), cS, smoothstep(.05, .44, aS));
                    float viewExt = exp(-hKm * (1.0 / 8.4)) * max(0.0, pathS - 1.0);
                    cS *= exp(-float3(.003, .009, .022) * min(viewExt, 3.5));
                    float hazeMax = sh == 0 ? .42 : (sh == 1 ? .38 : .32);
                    float hazeLo = sh == 0 ? .00 : (sh == 1 ? -.01 : -.02);
                    float hazeW = hazeMax * smoothstep(1.0, 5.0, pathS) * smoothstep(hazeLo, .18, eS);
                    cS = lerp(cS, replayHazeCol(eS, muRay), hazeW);
                    float ambFloor = sh == 2 ? .0005 : .00035;
                    float4 layerOut = float4(display(cS + ambFloor) * aS, aS);
                    if (sh == 0) {
                        o.light = layerOut;
                        o.guide.z = tS;
                    } else {
                        o.light = layerOut + o.light * (1.0 - aS);
                        o.guide.z = o.guide.z > 0 ? lerp(o.guide.z, tS, aS / max(.0001, o.light.a)) : tS;
                    }
                }
            }
        }

        // Ground and ocean shadows use the same configured shells.
        // Fade refined bank edges and low cumulus shadows independently as ground pixels widen.
        if (sun.w > 0 && receiver && o.light.a < .97) {
            float3 ground = p + d * surface;
            float3 gNrm = normalize(ground);
            float eG = dot(gNrm, sun.xyz);
            if (eG > 0 && length(ground) < eye.w + hHigh) {
                float pitch = surface * pixel;
                float viewPath = 1.0 / max(.18, abs(dot(gNrm, d)));
                float useLeo = 1.0 - smoothstep(orbitShadow.x, orbitShadow.y, pitch);
                float shLow = detail * (1.0 - smoothstep(orbitShadow.z, orbitShadow.w, pitch));
                float diskSh = smoothstep(3500.0, 10000.0, pitch);
                float trans = 1.0;
                [loop] for (int sh = 0; sh < 3; sh++) {
                    float hS = sh == 0 ? hLow : (sh == 1 ? hMid : hHigh);
                    float minBlur = sh == 0 ? 500.0 : (sh == 1 ? 700.0 : 1100.0);
                    float tr = crossings(ground, sun.xyz, eye.w + hS).y;
                    float blur = max(pitch * 1.4, max(tr * .014, minBlur));
                    float3 shadowN = normalize(ground + sun.xyz * tr);
                    float3 gnSh = geographic(shadowN);
                    float4 rawSh = replayAtlasRaw(gnSh, blur, sh);
                    float shVal = sh == 0 ? rawSh.r : (sh == 1 ? rawSh.g : rawSh.b);
                    [branch] if (useLeo > .01 && shVal > .02 && shVal < .98) {
                        float4 leoSh = replaySampleLEO(gnSh, blur, sh);
                        float leoVal = sh == 0 ? leoSh.r : (sh == 1 ? leoSh.g : leoSh.b);
                        shVal = lerp(shVal, leoVal, useLeo);
                    }
                    [branch] if (sh==2 && flightIce>0)
                        shVal = lerp(shVal,iceMask(shadowN,fronts(shadowN)),flightIce);
                    // Soft penumbra & Rayleigh-veiled max opacity: cool dark navy up close, slightly richer on full disks!
                    float edgeA = sh == 2 ? .28 : .24;
                    float edgeB = sh == 2 ? .90 : .88;
                    float maxOp = sh == 0 ? lerp(.42, .50, diskSh) : (sh == 1 ? lerp(.45, .54, diskSh) : lerp(.22, .28, diskSh));
                    float shadow = smoothstep(edgeA, edgeB, shVal) * maxOp;
#ifdef ASVC_REPLAY
                    [branch] if (sh==0 && shLow>.001) {
                        float3 low = orbitalLow(normalize(ground+sun.xyz*tr),sun.xyz,hLow,pitch*sqrt(viewPath),shLow);
                        // The resolved column already includes extinction.
                        // Match flight's vertical air attenuation here. The
                        // grazing path and user shadow strength apply below.
                        float air = exp(-airSegment(height,0,height)/46000);
                        shadow = lerp(shadow,low.x*air,low.y);
                    }
#endif
                    trans *= 1.0 - shadow;
                }
                // Atmospheric scatter between camera & ocean washes out ground shadow contrast on oblique rays!
                float airVeil = exp(-.40 * max(0.0, viewPath - 1.0));
                o.guide.y = saturate(1.0 - trans) * airVeil;
            }
        }

        // Limb atmospheric scatter blend (crisp lit Rayleigh limb + smooth terminator fade!)
        float closest = -dot(p, d);
        float3 tangent = p + d * closest;
        // Preserve the apparent width of the orbital atmospheric fringe.
        float altitudeMin = (length(tangent) - eye.w) * (6371000.0 / eye.w);
        [branch] if (closest > 0 && altitudeMin < 67000 && altitudeMin > -160000
                     && surface > closest - 1600000 && z > max(1000, closest * .38) * dot(look.xyz, d)) {
            // Keep the tangent for fringe width. On disk it lies inside the
            // planet, past the visible atmosphere and possibly into sunset.
            float3 airPoint = p + d * min(closest, groundHit);
            float eA = dot(normalize(airPoint), sun.xyz);
            float high = smoothstep(4000, 32000, altitudeMin);
            float day = smoothstep(-.105, .02, eA + .046 * high);
            float3 low = lerp(float3(1,.24,.065) * smoothstep(-.09, .01, eA), float3(.64,.81,1), smoothstep(-.028,.23,eA));
            float3 limbTint = lerp(low, float3(.052,.25,.84), high);
            float edge = smoothstep(-160000, 0, altitudeMin) * (1 - smoothstep(5000, 67000, altitudeMin));
            float aL = day * edge * (.23 + .32 * o.light.a) * smoothstep(65000, 180000, height);
            o.light = lerp(o.light, float4(display(limbTint), 1), aL);
        }
        float elevation = dot(normalize(p + d * surface), sun.xyz);
        o.guide.y *= sun.w * smoothstep(0, .105, elevation) * lerp(1.0, .62, farWeight);
        return o;
    }
#endif
    // Composite back to front. The middle deck can remain visible
    // above terrain or beyond the tangent to the low deck.
    [loop] for (int i=0;i<decks;i++) {
        float bankHeight = decks==1 ? layer.x+.36*span : (i==0 ? layer.x+.24*span : midHeight);
        // Intersect the upper boundary first, even on rays that miss
        // the centre sphere. Restrict integration to the near chord.
        float halfDepth = decks==2 ? span*(i==0 ? .19 : .15) : 0;
        float2 lower = crossings(p,d,eye.w+bankHeight+halfDepth);
        float t = orbitHit(lower);
        if (t>0 && t<surface) {
            float3 n = normalize(p+d*t);
            float grazing = 0;
            float chord = 0;
#ifdef ASVC_EARTH
            if (decks==2) {
                float2 baseHit = crossings(p,d,eye.w+bankHeight-halfDepth);
                float last = min(surface,min(baseHit.x,.5*(lower.x+lower.y)));
                chord = max(0,last-t);
                grazing = 1-smoothstep(.055,.18,abs(dot(n,d)));
                t += .5*chord;
                n = normalize(p+d*t);
            }
#endif
            float e = dot(n,sun.xyz);
            float path = 1/max(.16,abs(dot(n,d)));
            float footprint = t*pixel*sqrt(path);
            float far = max(farWeight,smoothstep(3100,6900,footprint/style.x));
            float2 bank = bankProfile(n,footprint,far,i);
#ifdef ASVC_EARTH
            // Two extra quadrature points only on the narrow limb.
            [branch] if (grazing>0) {
                float3 delta = d*(.37*chord);
                float2 front = bankProfile(normalize(p+d*t-delta),footprint,far,i);
                float2 back = bankProfile(normalize(p+d*t+delta),footprint,far,i);
                bank = lerp(bank,.4*bank+.3*(front+back),grazing);
                float tangent = length(p+d*t)-eye.w-bankHeight;
                float rim = 1-smoothstep(halfDepth*(.70*bank.y-.4),halfDepth,tangent);
                bank.x *= lerp(1,rim,grazing);
            }
#endif
            float coverage = bank.x;
            float tau = coverage*coverage*layer.w*(layer.y-layer.x)*.34;
            if (decks==2) tau *= .61+.78*bank.y;
            float opacity = (1-exp(-tau*path))*(.60+.32*coverage);
            float3 tint = lerp(float3(1,.34,.14),float3(1,.97,.96),smoothstep(-.08,.26,e));
            float3 c = tint*(.25+.73*saturate(1.55*e))*(.60+.42*coverage);
            float daylight = smoothstep(-.065,.085,e);
            float relief = 0;
#ifdef ASVC_EARTH
            if (hasWeather()) {
                // The sun remains visible above the surface terminator.
                float h = bankHeight+(.38*bank.y-.14)*span;
                float dip = sqrt(2*h/eye.w);
                daylight = smoothstep(-.014,.046,e+dip);
                relief = (1-smoothstep(.14,.49,e))*daylight;
                float3 crownPos = n*(eye.w+h);
                float3 normal = cross(ddx(crownPos),ddy(crownPos));
                normal *= rsqrt(max(1e-8,dot(normal,normal)));
                normal *= sign(dot(normal,n));
                float slopeLight = clamp(dot(normal,sun.xyz)-e,-.42,.42);
                c *= (.72+.48*bank.y)*(1+.51*slopeLight*(1-grazing)*(1-smoothstep(.52,.94,e)));
            }
#endif
            [branch] if (((decks==1 && far<1 && e>0) || relief>0) && coverage>.01) {
                float reach = lerp(1800*style.x,clamp(2*footprint,6400,22000),relief);
                float3 toward = normalize(n+(sun.xyz-n*e)*(reach/eye.w));
                float2 blocker = bankProfile(toward,footprint,far,i);
                c *= 1+(1-far)*clamp(.29*(coverage-blocker.x),-.23,.12);
#ifdef ASVC_EARTH
                if (hasWeather()) {
                    float slope = (bank.y-blocker.y)*(layer.y-layer.x)/reach;
                    float lit = smoothstep(-.22,.37,1.12*slope+.49*(bank.y-.55)+e*.4);
                    float3 direct = lerp(float3(1,.19,.054),float3(1,.83,.60),smoothstep(-.034,.15,e));
                    float3 ambient = float3(.086,.094,.115)*(.60+bank.y*.52);
                    float3 twilight = ambient+direct*(.035+.64*lit)*(.64+.46*bank.y);
                    c = lerp(c,twilight,relief);
                }
#endif
            }
#ifdef ASVC_EARTH
            [branch] if (decks==2 && i==0 && daylight>0 && opacity>.01) {
                float3 hit = n*(eye.w+bankHeight);
                float travel = crossings(hit,sun.xyz,eye.w+midHeight).y;
                float3 shadowN = normalize(hit+sun.xyz*travel);
                float2 overhead = float2(atlas(shadowN,footprint).g,.55);
                [branch] if (far<1)
                    overhead = lerp(bankProfile(shadowN,footprint,far,1),overhead,far);
                c *= 1-.43*overhead.x*(.56+.65*overhead.y);
            }
#endif
            c = lerp(c,float3(.31,.56,.89),.48*smoothstep(1,6,path));
            o.light=float4(display(c*daylight+.00035)*opacity,opacity)+o.light*(1-opacity);
            o.guide.z=o.guide.z>0 ? lerp(o.guide.z,t,opacity/max(.0001,o.light.a)) : t;
        }
        // Project both decks onto terrain. Keep spacecraft
        // and other foreground geometry out of the terrain shadow mask.
        if (sun.w>0 && receiver) {
            float3 ground = p+d*surface;
            float e = dot(normalize(ground),sun.xyz);
            if (e>0 && length(ground)<eye.w+bankHeight) {
                float travel = crossings(ground,sun.xyz,eye.w+bankHeight).y;
                float3 n = normalize(ground+sun.xyz*travel);
                float cover;
#ifdef ASVC_EARTH
                [branch] if (decks==2 && farWeight>=1) {
                    cover = atlas(n,surface*pixel)[i];
                } else if (decks==2) {
                    // Evaluate the same mask at the sun ray intersection.
                    // Filter over the projected solar disk and fade to
                    // regional coverage when the offset is subpixel.
                    float pitch = surface*pixel;
                    float blur = max(pitch,travel*.0093);
                    float4 region = atlas(n,blur);
                    cover = region[i];
                    float offset = travel*sqrt(saturate(1-e*e));
                    float detail = (1-farWeight)*smoothstep(.5,3,offset/max(1,pitch))*(1-smoothstep(.75,.97,o.light.a));
                    [branch] if (detail>0 && cover>.002 && cover<.995) {
                        float far = max(farWeight,smoothstep(3100,6900,blur/style.x));
                        float2 mask = earthBank(n,region,blur,far,i);
                        float tau = mask.x*mask.x*layer.w*span*.34*(.61+.78*mask.y);
                        float blocked = (1-exp(-tau/max(.24,e)))*(.6+.4*mask.x);
                        cover = lerp(cover,blocked,detail);
                    }
                }
                else
#endif
                cover = bankProfile(n,surface*pixel,max(farWeight,smoothstep(3100,6900,surface*pixel/style.x)),i).x;
                o.guide.y += (1-o.guide.y)*cover;
            }
        }
    }
    float iceT = orbitHit(upper);
    if (iceT>0 && iceT<surface) {
        float3 n = normalize(p+d*iceT);
        float alpha = 0;
#ifdef ASVC_EARTH
        [branch] if (hasWeather()) {
            alpha = atlas(n,iceT*pixel).a;
            float3 m = oblique(geographic(n));
            float ice = earthTile(m*(eye.w/859950)+.062*sin(m.zxy*61),m*m,iceT*pixel/859950).b;
            alpha *= clamp(1+1.52*ice,.25,1.75);
        } else
#endif
        {
            alpha = atlas(n,iceT*pixel).a;
            if (farWeight<1)
                alpha = lerp(iceMask(n,fronts(n)),alpha,farWeight);
        }
        float e = dot(n,sun.xyz);
        float3 c = lerp(float3(1,.32,.14),float3(.85,.92,1),smoothstep(-.08,.29,e));
        float iceLight = smoothstep(-.15,.07,e);
#ifdef ASVC_EARTH
        if (hasWeather()) iceLight = smoothstep(-.015,.085,e+sqrt(2*iceHeight()/eye.w));
#endif
        o.light = float4(display(c*iceLight+.003)*alpha,alpha)+o.light*(1-alpha);
    }
#ifdef ASVC_EARTH
    // A thin veil at the tangent blends the cloud edges into Scatterer.
    // The upper fringe stays blue after the lower air turns orange.
    float closest = -dot(p,d);
    float3 tangent = p+d*closest;
    float altitudeMin = length(tangent)-eye.w;
    [branch] if (decks==2 && closest>0 && altitudeMin<67000 && altitudeMin>-160000
                 && surface>closest-1600000 && z>max(1000,closest*.38)*dot(look.xyz,d)) {
        float e = dot(normalize(tangent),sun.xyz);
        float high = smoothstep(4000,32000,altitudeMin);
        float day = smoothstep(-.105,.02,e+.046*high);
        float3 low = lerp(float3(1,.24,.065),float3(.64,.81,1),smoothstep(-.028,.23,e));
        float3 tint = lerp(low,float3(.052,.25,.84),high);
        float edge = smoothstep(-160000,0,altitudeMin)*(1-smoothstep(5000,67000,altitudeMin));
        float a = day*edge*(.23+.32*o.light.a)*smoothstep(65000,180000,height);
        o.light = lerp(o.light,float4(display(tint),1),a);
    }
#endif
    float elevation = dot(normalize(p+d*surface),sun.xyz);
    float strength = smoothstep(0,.22,elevation)*lerp(.72,.23,farWeight);
#ifdef ASVC_EARTH
    if (decks==2) strength = smoothstep(0,.105,elevation)*lerp(1,.30,farWeight);
#endif
    o.guide.y *= sun.w*strength;
    return o;
}

// Nearby opaque objects are composited at display resolution. Keep
// tracing the background through them so their silhouettes never enter
// the reprojected cloud or ground-shadow buffers.
static const float foregroundDepth = 128;
bool maskForeground() {
    return look.w==0 && style.w==0 && orbit.x==0;
}
bool foregroundMask(int2 pixel, float z) {
    if (!maskForeground()) return false;
    if (z<foregroundDepth) return true;
    // A distant mast can still erase multiple sparse updates as it pans.
    // Trace through narrow silhouettes bounded by sky, leaving continuous
    // terrain and its ground shadow on the regular depth path.
    [branch] if (z<1000) {
        int2 span = int2(16*options.x,0);
        return pixel.x>=span.x && pixel.x+span.x<target.x &&
               min(sceneZ(pixel-span),sceneZ(pixel+span))>80000;
    }
    return false;
}
float flightDepth(int2 pixel) {
    float z = sceneZ(pixel);
    return foregroundMask(pixel,z) ? 1e9 : z;
}

// Reserve the first few intervals for the camera neighbourhood. Taking
// the minimum of two increasing schedules keeps the march monotonic.
float nearBoundary(float index, float t, float weight) {
    float x = index*min(1,48/style.y);
    // Let the first few hundred metres expand smoothly before the
    // regular grid takes over. A sudden jump can skip an entire lobe.
    float tail = max(0,x-4);
    float front = (x*(12+4*x)+11*tail*tail*tail)*style.x;
    return lerp(t,min(t,front),weight*(1-smoothstep(9,13,x)));
}

// Planet-centred positions round to half metres at Earth radius.
// Retain sub-metre height changes across nearby rays at grazing angles.
float flightHeight(float3 q, float travel, float slope, float height) {
    float rise = travel*slope;
    float local = height + rise + (travel*travel-rise*rise)*(.5/eye.w);
    return lerp((local-layer.x)/(layer.y-layer.x),altitude(q),smoothstep(600,1800,travel));
}

// Exact near-chord intersection with planet-centred altitude shell eye.w + h.
// Uses (rad - rMid)*(rad + rMid) to avoid float32 R^2 cancellation at Earth radius.
float shellCrossing(float along, float rMid, float h, float start, float end) {
    float rad = eye.w + h;
    float disc = (rad - rMid) * (rad + rMid);
    float t = disc > 0 ? along - sqrt(disc) : start;
    return clamp(t, start, end);
}

// Fixed world-altitude ladder for descending planet-hitting rays: concentrates
// 75% of outer steps inside the active cloud deck [layer.x, layer.y] while
// staying 100% invariant to camera altitude, ceiling crossings and FOV.
float shellAltitude(float u) {
    float hCeil = ceiling();
    float hTop = min(hCeil, layer.y + .22*(layer.y - layer.x));
    float hBot = max(0, layer.x - .06*(layer.y - layer.x));
#ifdef ASVC_REPLAY
    hBot = 0;
#endif
    if (u <= .125) return lerp(hCeil, hTop, u * 8);
    if (u <= .875) return lerp(hTop, hBot, (u - .125) / .75);
    return lerp(hBot, 0, (u - .875) * 8);
}

// Keep the distance fade for lighting consistency. Filter the finest erosion
// first when the pixel cone or the length of a density probe grows too large.
// Refinement probes use their own shorter integration interval.
float viewDetail(float t, float ds, float pixelAngle) {
    float footprint = max(t*pixelAngle, ds*.5)/style.x;
    return (1-smoothstep(26000,56000,t/style.x)) *
           (1-.5*smoothstep(24,96,footprint)) * (1-smoothstep(96,320,footprint));
}

FlightWeather intervalWeather(FlightWeather a, FlightWeather b, FlightWeather curve, float u) {
    u = saturate(u);
    return lerp(a,b,u) + curve*(1-abs(2*u-1));
}

// Shared with Cloud Lab. A positive depth advances toward the camera.
// Wrap each uniform segment onto the camera grid without moving its bounds.
float cameraPhase(float entryDepth, float spacing, float noise01) {
    return frac(entryDepth / max(spacing, 1e-6) + noise01);
}

Result VolumeTo(Raster r,float z) {
    Result o;
    uint cameraProbes = 0;
#ifdef ASVC_PROBE_STATS
    uint emptyProbes=0, refinedProbes=0, integratedProbes=0;
#endif
    if (style.w==5) {
        // Longitude vs height at camera latitude in the weather frame.
        float lat = normalize(eye.xyz).y;
        float lon = 6.2831853*r.uv.x;
        float2 xz = float2(cos(lon),sin(lon))*sqrt(saturate(1-lat*lat));
        float3 x = float3(xz.x,lat,xz.y)*(eye.w+ceiling()*(1-r.uv.y));
        Cell probe = emptyCell();
        float rho = density(x,altitude(x),weather(x),true,probe);
        o.light = float4(saturate(rho).xxx,1);
        o.guide = 0;
        return o;
    }
    float3 p = eye.xyz, d = rayAt(r.uv);
    float surface = surfaceDistance(p,d,z);
    float height = length(p)-eye.w;
    float above = smoothstep(layer.y,layer.y+24000,height);
    o.guide = float4(z,0,0,0);
    float iceRange;
    float4 ice = cirrus(p,d,surface,above,iceRange);
    float2 outer = crossings(p,d,eye.w+ceiling());
    float2 inner = crossings(p,d,eye.w);
    float4 air = style.w==0 ? shafts(p,d,crossings(p,d,eye.w+layer.x),surface) : 0;
    o.light = height>iceHeight() ? ice+air*(1-ice.a) : air+ice*(1-air.a);
    float start = max(0,outer.x), end = min(surface,outer.y);
    if (inner.x>0) end = min(end,inner.x);
    else start = max(start,inner.y);
    float alongRay = -dot(p, d);
    float rMid = length(p + d * alongRay);
    float farBlend = 0;
#ifdef ASVC_REPLAY
    // A long view through vacuum need not be hazy. Use incidence at the
    // near cloud shell to isolate grazing paths, independent of camera FOV.
    // Cap the distance at closest approach for cirrus-only shell misses.
    float limbRange = min(start,max(0,alongRay));
    float bankRange = 0;
    float limb = hasWeather() ? smoothstep(ceiling(),ceiling()+20000,height)
               * smoothstep(95000,330000,limbRange)
               * (1-smoothstep(.075,.37,saturate((alongRay-limbRange)/(eye.w+ceiling())))) : 0;
#endif
    [branch] if (end > start) {
        // Keep the base LOD independent of the lens. The extra handoff
        // below is restricted to unresolved pixels on grazing replay rays.
        float refFootprint = start * .00075;
#if !defined(ASVC_TOWER_FIXTURE) && !defined(ASVC_SINGLE_CUMULUS)
        farBlend = smoothstep(320000,1200000,start/style.x);
#ifdef ASVC_REPLAY
        float pitch = start*2*length(dy.xyz)/ceil(target.y/options.x);
        farBlend = max(farBlend,smoothstep(.62,.94,limb)*smoothstep(220,570,pitch));
#endif
#endif
        float4 distant = 0;
        if (farBlend>0) {
            // A tangent ray can traverse both sides of the shell. Keep
            // the projected bank on the near chord even when the ray just
            // clears sea level. Limit unresolved coverage to the deck.
            float mid = layer.x+.36*(layer.y-layer.x);
            float2 bank = crossings(p,d,eye.w+mid);
            float closest = -dot(p,d);
            float t = min(bank.x,closest);
            float tangent = length(p+d*closest)-eye.w;
            float visible = 1-smoothstep(mid,layer.y,tangent);
            float range = clamp(t,start,end);
            distant = distantDeck(p+d*range,d,refFootprint)*visible;
#ifdef ASVC_REPLAY
            if (distant.a>0) bankRange = range;
#endif
        }
        [branch] if (farBlend>=1) {
            distant += air*(1-distant.a);
            o.light = ice + distant*(1-ice.a);
        } else {
    float2 position = r.pos.xy + foregroundFX.zw; // Global pixel in a tiled reference render.
    uint2 pixel = uint2(int2(floor(position)));
    // 64x64 RG8 void-and-cluster blue noise tile, paired with R2 temporal rotation below.
    float2 bn = blueNoise.Load(int3(pixel & 63u, 0));

    // Descending from above the bank, concentrate samples toward
    // the low deck. Keep the common horizon grid near the sea tangent.
    float slope = dot(d,normalize(p));
    float descent = smoothstep(layer.y*.72,layer.y,height)
                  * (1-smoothstep(-.115,-.042,slope))
                  * (1-smoothstep(ceiling(),2*ceiling(),height));
    // Vary the quadrature offsets independently, keeping the camera ray
    // fixed. Reduce displacement where the lower deck is thin.
    float jitter = frac(bn.x + temporal.y*.75487767);
    float cameraNoise = frac(bn.y + temporal.y*.56984029);
    float phase = cameraNoise;
    // Once the camera is above the entire shell, the endpoints already
    // bracket the layer. Randomly moving the interval grid also moves
    // its weather anchors by kilometres during a zoom without history.
    float overhead = smoothstep(ceiling(),2*ceiling(),height);
    // Continuous planet-surface incidence cosine: 0 at sea tangent on any
    // body radius, invariant to camera distance along the ray and to FOV.
    float groundCos = inner.x > 0 ? saturate(-dot(normalize(p + d * inner.x), d)) : 0;
    float shellWeight = smoothstep(layer.y - .15*(layer.y - layer.x), layer.y + .08*(layer.y - layer.x), height)
                      * smoothstep(.04, .16, groundCos) * (1 - farBlend);
    // Keep weather anchors locked on shellWeight>0, while retaining gentle
    // blue-noise sub-step/shell dithering so sloping cloud domes never show
    // iso-altitude contour rings (even at 96-160 steps), without speckling
    // low-budget cold frames that have no temporal history.
    float dither = max(saturate(temporal.x/3), smoothstep(64,128,style.y));
    float shellShift = (jitter - .5) * lerp(.55,.80,dither);
    float deckBias = descent + overhead * (1-smoothstep(-.115,-.042,slope)) * step(0,inner.x) * (1-farBlend);
    jitter = lerp(jitter,.5,descent*.91);
    phase = lerp(phase,.5,max(descent*.58, max(lerp(.82,.35,dither)*shellWeight, .86*overhead*(1-shellWeight))));
    jitter = lerp(jitter,.5,.965*overhead);
    float span = end-start;
    float budget = lerp(style.y,max(12,style.y*.38),orbit.x);
#if defined(ASVC_REPLAY) && !defined(ASVC_FULL_HORIZON_SAMPLING)
    // Only thin shallow rays when even the nearest possible hit is
    // distant and unresolved. Zoom and reference renders keep full steps.
    float footprint = start*2*length(dy.xyz)/ceil(target.y/options.x);
    float unresolved = smoothstep(80000,180000,start)*smoothstep(80,220,footprint)
                     * (1-smoothstep(.12,.24,-slope))*horizonSettings.y;
    budget -= min(.25*budget,max(0,budget-24))*unresolved*(1-smoothstep(48,64,style.y));
#endif
    float stepCount = min(budget,max(1,span/(style.x*42)));
    // For long paths starting in cloud, shorten the first steps even
    // further. Otherwise the near wall is lit in visible horizontal slices.
    float inside = smoothstep(layer.x-200,layer.x,height)*(1-smoothstep(layer.y,ceiling()+200,height));
    float bias = (1-above)*smoothstep(8000,60000,span)*lerp(.91,.993,inside);
    float close = inside*smoothstep(18000,80000,span);
    // Dither by a few step intervals. Excessive displacement varies
    // the near-wall spacing and turns small creases into speckle.
    float warp = (jitter-.5)*min(.25,24/stepCount)*smoothstep(7000,35000,span);
    // Short rays use fixed metre spacing. Shift the interval lattice by
    // one stratified phase per pixel so a smooth deck cannot trace arcs
    // at each step radius. Keep the two shell endpoints fixed.
    float shift = (jitter-.5)*(1-smoothstep(7000,21000,span/style.x));
    // Anchor only short rays to fixed metre spacing. Longer paths need
    // increasing spacing to reach the far side of the cloud layer.
    float anchor = inside*(1-smoothstep(4000,15000,span/style.x));
    float nearRate = min(1,stepCount*style.x*60/span);
    // Keep the near part of long flight rays on common distance shells.
    // A neighbouring sky ray can be hundreds of km longer than a sea ray.
    // Blend into cubic spacing over the first 120 scaled km, then
    // stretch only the last intervals to cover the rest of the shell.
    float grid = smoothstep(10000,56000,span/style.x)*(1-smoothstep(15000,32000,height/style.x));
    // Above the deck, the lower cloud layer is at the far end of a
    // descending ray. Avoid spending its budget on empty air near the eye.
    grid *= 1-descent;
    anchor *= 1-descent;
    bias *= 1-descent;
    float horizon = sqrt(ceiling()*(2*eye.w+ceiling()));
    float radius = min(horizon,120000*style.x);
    float extent = lerp(span,radius,grid);
    // At the sea tangent, the far end jumps from the horizon to the
    // far side of the shell. Schedule the same tail on both sides.
    float tangent = horizon + sqrt(max(0,height*(2*eye.w+height)));
    float reach = max(span,min(outer.y-start,tangent));
    float tail = max(0,lerp(span,reach,grid)-extent);
#ifdef ASVC_REPLAY
    // Concentrate the first intervals before the horizon grid expands
    // their range. Otherwise the first step peaks just below the horizon
    // and can skip a nearby cloud edge on shallow descending rays.
    bias = max(bias,inside*(1-descent)*.993*smoothstep(0,36000,span));
#endif
    bias = lerp(bias,.993,grid);
    close = lerp(close,1,grid);
    // Reduce displacement on the shared grid smoothly (exponential falloff avoids
    // a sharp warp cliff just below the sea horizon as grid leaves 1.0).
    warp *= exp2(-6.26*grid);
#ifdef ASVC_REPLAY
    // Stagger lighting intervals across shallow low-flight rays. Keep the
    // shared grid at the sea tangent and fade out before the descent schedule.
    if (hasWeather()) {
        float lowFlight = 1-smoothstep(.35*layer.y,.72*layer.y,height);
        float grazing = smoothstep(0,.012,groundCos)*(1-smoothstep(.06,.12,groundCos));
        shift += grid*(jitter-.5)*grazing*lowFlight;
    }
    // A camera pullback can slide widely spaced weather anchors across
    // a whole low cloud. Use the existing midpoint correction sooner
    // on shallow rising rays, fading out at the tangent and at high quality.
    float risingDeck = hasWeather() ? grid*(1-smoothstep(.35*layer.y,.72*layer.y,height))
                     * smoothstep(0,.02,slope)*(1-smoothstep(.12,.24,slope))
                     * (1-smoothstep(32,64,style.y)) : 0;
#endif
    float stable = inside*smoothstep(700,1700,span/style.x)*smoothstep(12,24,stepCount);
    stable *= 1-descent;
    // Long grazing paths are not near-field rays: forcing the first intervals onto
    // the metre-scale near ladder leaves irregular jumps through the 10-60 km deck.
    stable *= 1-smoothstep(12000,30000,span/style.x);
#ifdef ASVC_REPLAY
    // At high step counts the fixed near grid can pin samples across an
    // entire thin bank. Let the shifted intervals take over on downward
    // rays, leaving the grazing and above-deck schedules alone.
    float downBank = hasWeather() ? inside*(1-descent)*smoothstep(.12,.32,-slope) : 0;
    float fineGrid = smoothstep(48,112,style.y);
    stable *= 1-downBank*fineGrid;
#endif
    float t = start;
    float mu = dot(d,sun.xyz);
    // Zero-filled frames from older clients use the profile defaults.
    float cameraTermination = effects.w > 0 ? effects.w : .03;
    float transmission = 1;
    float3 light = 0;
    // Bracket weather by world distance rather than a fixed 4-step cadence so
    // long grazing steps never interpolate across curved fronts (invariant to style.y).
    FlightWeather wa = weather(p+d*start), wb = wa;
    float ta = start, tb = start;
    Cell cell = emptyCell();
    float visibility = 0, firstHit = -1, rangeSum = 0, range2Sum = 0;
    float3 radiance = 0;
    float prevT = start;
    bool prevEmpty = true;
    float sunPhase = lerp(frac(jitter+phase),.5,max(overhead,shellWeight*.85));
    float pixelAngle = 2*length(dy.xyz)/ceil(target.y/options.x);
    int idx = 0, splits = 0;
    [loop] for(int iter=0; iter<(int)style.y+2 && idx<(int)style.y && t<end; iter++) {
        float u = rayFraction(idx+1,stepCount,shift,bias,close,warp,anchor,nearRate);
        u += .46*deckBias*u*(1-u);
        float baseNext = min(end,start + nearBoundary(idx+1,extent*u + tail*pow(u,8),stable));
        float suBase = saturate((idx+1)/budget);
        float su = idx+1>=budget ? 1 : saturate((idx+1+shellShift)/budget);
        float next = shellWeight>0 ? lerp(baseNext, shellCrossing(alongRay,rMid,shellAltitude(su),start,end), shellWeight) : baseNext;
        float stride = max(next-t,0);
        if (stride<=0) { idx++; continue; }
        if (next > tb) {
            if (t < tb) {
                wa = lerp(wa, wb, saturate((t-ta)*rcp(max(.01,tb-ta))));
                ta = t;
            } else {
                ta = tb;
                wa = wb;
            }
            float spacing = 600;
#if defined(ASVC_REPLAY) && defined(ASVC_COARSE_WEATHER)
            spacing += 1800*smoothstep(650000,2000000,eye.w);
#endif
            tb = min(end, max(next, t + spacing*style.x));
            wb = weather(p+d*tb);
        }
        // Conservative weather + altitude envelope skip: avoid running inner sub-samples
        // across provably clear sky/ocean intervals.
        float hA = flightHeight(p+d*t, t, slope, height);
        float hB = flightHeight(p+d*next, next, slope, height);
        float hMin = min(hA, hB), hMax = max(hA, hB);
        if (t < alongRay && alongRay < next)
            hMin = min(hMin, (rMid - eye.w - layer.x) / (layer.y - layer.x));
        bool longWeather = (tb - ta) > 8000*style.x;
        bool mayLow = (longWeather || max(wa[0].x, wb[0].x) >= .035) && hMax > min(wa[0].z, wb[0].z) + .005 && hMin < max(wa[0].z, wb[0].z) + 1.16;
        bool aboveLow = false;
#if defined(ASVC_REPLAY) && !defined(ASVC_SINGLE_CUMULUS)
        // Short intervals have linear weather. Bound the whole low
        // profile with the maximum depth and cellular relief, or the
        // tighter rim/roll top when both anchors are fully organized.
        float depthLimit = max(wa[1].x,wb[1].x);
        float organized = min(wa[3].w+wa[3].z,wb[3].w+wb[3].z);
        float maxHeight = organized>=1 ? 1.05 : bankHeightLimit*(1+.42*max(wa[1].w,wb[1].w));
        aboveLow = tb-ta<=2500*style.x && hMin>=max(wa[0].z,wb[0].z)+maxHeight*depthLimit+.001;
#endif
        // Mid-level envelope: level <= 1.09 + .29*.5 and thickness <= .195.
        bool mayMid = hMin < 1.431 && hMax > .65 && (longWeather || max(wa[0].w, wb[0].w) > .54);
        bool mayStorm = options.w > layer.y && hMin < (options.w - layer.x) / (layer.y - layer.x) && (longWeather || min(wa[0].y, wb[0].y) < .96);
        // A cached inactive storm tile can be skipped only while the entire
        // ray segment stays inside it. At radius >= eye.w the normalized tile
        // coordinate moves by at most stride / tile pitch in any direction.
        // A neighbouring stable column may still sit under an active
        // anvil. Prove clearance for the extra skip from tile geometry,
        // independently of the coarse stability test above.
        bool stormFree = options.w<=layer.y;
        bool cachedInactive = cell.energy>=0 && cell.energy<.10;
        [branch] if (!mayMid && ((!mayLow && mayStorm && cachedInactive) ||
                    (aboveLow && cell.energy<.10))) {
            float3 midpoint = p+d*(t+.5*stride);
#ifdef ASVC_REPLAY
            midpoint = flightAdvectLow(midpoint);
#endif
            float3 delta = normalize(midpoint)*(eye.w/cellPitch())+cellOrigin()-.5-cell.tile;
            float radius = .5*stride/cellPitch();
            bool sameTile = max(abs(delta.x),max(abs(delta.y),abs(delta.z))) + radius < .499;
            mayStorm = mayStorm && !(sameTile && cachedInactive);
#ifdef ASVC_REPLAY
            // Outside the core the cached tile may still be unevaluated.
            // Only skip if the whole segment misses convection's .14 test.
            float3 core = delta-(cell.seed.rga-.5)*.16;
            float reach = .375+radius;
            stormFree = stormFree || (sameTile && (cachedInactive || dot(core,core)>=reach*reach));
#endif
        }
        if (!mayLow && !mayMid && !mayStorm) {
            prevT = next;
            prevEmpty = true;
            t = next;
            idx++;
            continue;
        }
        // Integrate transmittance front to back. Keep lighting() outside the j-loop
        // (preserving FXC register occupancy), splitting a cloud-hitting outer step
        // while transmission is still high so the sunlit entry skin and core each get lit.
        float invSpan = rcp(max(.01,tb-ta));
        int samples = stride>150*style.x ? 2 : 1;
        if (t<16000*style.x && inside>.1)
            samples = min(t<8000*style.x ? 5 : 4, 1+(int)(stride/(78*style.x)));
        float longWeight = max(grid, (1-farBlend)*smoothstep(30000,90000,span/style.x)*(1-smoothstep(.12,.30,groundCos)));
        samples = max(samples,min(12,(int)ceil(longWeight*stride/(style.x*400))));
        if (inside>0 && t<850*style.x)
            samples = max(samples,min(5,(int)ceil(stride/(style.x*12+.11*t))));
        float subWeight = max(descent, shellWeight * step(.125, suBase) * step(suBase, .90));
        samples = max(samples,min(4,(int)ceil(subWeight*stride/(195*style.x))));
        if (!mayLow && !mayMid) samples = min(samples, 2);
        // A long grazing interval can cross a front between its endpoints.
        // Integrate a piecewise linear envelope through one shared midpoint.
        // Fade the correction in continuously as the span grows.
        float weatherBlend = longWeight*smoothstep(2500,6500,(tb-ta)/style.x);
#ifdef ASVC_REPLAY
        // Resolve the low-deck profile before interpolating density. Keep
        // the linear weather bounds used to reject clear intervals intact.
        if (mayLow && !aboveLow)
            weatherBlend = max(weatherBlend,risingDeck*smoothstep(600,1800,(tb-ta)/style.x));
#endif
        FlightWeather curve = 0;
        [branch] if (weatherBlend>0)
            curve = weatherBlend*(weather(p+d*(.5*(ta+tb))) - .5*(wa+wb));
        float cuCrossing = 0, thinCrossing = 0;
#if defined(ASVC_REPLAY) && !defined(ASVC_SINGLE_CUMULUS) && !defined(ASVC_TOWER_FIXTURE)
        // A rising ray can miss the entire base of a nearby thermal.
        // Subdivide only across the low layer. Fade out toward the
        // horizon and in distant or mixed weather.
        float cuDepth = max(.05,max(wa[1].x,wb[1].x));
        float cuBase = max(wa[0].z,wb[0].z);
        float cuWeight = max(wa[2].w,wb[2].w);
        // Refine the translucent base by at most one probe. At normal
        // quality the first 850 scaled metres already get finer sampling.
        float baseWeight = 1-smoothstep(.05,.10,hMin-cuBase);
        float rangeWeight = 1-smoothstep(2000,4000,t/style.x);
        rangeWeight *= max(fineGrid,smoothstep(600,950,t/style.x));
        float spacing = downBank*baseWeight*rangeWeight*(hMax-hMin);
        if (mayLow && samples<5 && spacing>.004*samples)
            samples++;
        // Nearby wisps can fall between probes before entry refinement
        // sees a hit. At low step budgets use the existing blue-noise
        // phase and keep more probes through shallow rising crossings.
        if (hasWeather() && mayLow && !aboveLow && slope>0 && height<layer.x && t<12000*style.x) {
            float coarse = 1-smoothstep(32,64,style.y);
            float crossing = smoothstep(0,.12-.04*coarse,slope)*(1-smoothstep(8500,12000,t/style.x))
                           * (1-smoothstep((.5+.25*coarse)*layer.x,layer.x,height));
            thinCrossing = coarse*crossing*grid;
            int cap = 6+(int)round(4*coarse);
            samples = max(samples,min(cap,(int)ceil(crossing*grid*stride/(110*style.x))));
        }
        if (mayLow && cuWeight>0 && slope>0 && t<12000*style.x) {
            cuCrossing = cuWeight*smoothstep(0,.12,slope)*(1-smoothstep(6500,12000,t/style.x))
                       * (1-smoothstep(.92*cuDepth,1.53*cuDepth,hMin-cuBase));
            float rise = (hMax-hMin)/cuDepth;
            float probes = max(rise*16,stride/(250*style.x));
            samples = max(samples,min(6,(int)ceil(cuCrossing*probes)));
        }
#endif
#if defined(ASVC_REPLAY) && !defined(ASVC_FULL_HORIZON_SAMPLING)
        // Thin only heavily subdivided grazing intervals.
        // The near grid, weather bracket, cloud entry refinement and opacity
        // integration still cover the complete ray. Protect zoom and references.
        [branch] if (samples>4 && grid>0 && style.y<64 && t>20000) {
            float column = airColumn(height, layer.x+hA*(layer.y-layer.x), t, alongRay, rMid);
            float loss = grid*smoothstep(20000,90000,column)
                       * smoothstep(32,100,t*pixelAngle)*(1-smoothstep(32,64,style.y));
            // Stochastic rounding spreads count transitions across pixels.
            // Keep the per-pixel threshold fixed across temporal updates.
            int saved = (int)floor(.40*samples*loss + min(bn.x,.999));
            samples = max(4,samples-saved);
        }
#endif
#if defined(ASVC_REPLAY) && defined(ASVC_DISTANT_STEP)
        float coarse = smoothstep(18,65,t*pixelAngle/style.x)*(1-smoothstep(32,64,style.y));
        if (coarse>0) {
            float spacing = lerp(65,ASVC_DISTANT_STEP,coarse);
            samples = min(samples,max(1,(int)ceil(stride/(spacing*style.x))));
        }
#endif
        float ds = stride/samples;
        // Flight t increases away from the camera. Empty cells and entry
        // refinement must use the same phase as the primary density probes.
        float offset = cameraPhase(-t,ds,cameraNoise);
#ifdef ASVC_REPLAY
        // The midpoint correction is nonnegative in weight. Bound it separately
        // so the clear test covers every subprobe, including the far end.
        [branch] if ((aboveLow && !mayMid && stormFree) ||
                     (wa[0].x==0 && wb[0].x==0 && curve[0].x<=0 &&
                      max(wa[0].w,wb[0].w)+max(0,curve[0].w)<.53999)) {
            // Preserve the actual last probe for entry refinement, not the cell end.
            prevT = t+((samples-1)+offset)*ds;
            prevEmpty = true;
            t = next;
            idx++;
            continue;
        }
#endif
        float travel = 0, opacity = 0, litTravel = 0, litWeight = 0;
        // Match the lighting centroid. A single segment can cross both
        // the convective core and an unrelated sheet of cloud.
        float litStorm = 0;
        bool needFine = transmission>.15;
        float stepEnd = next;
        bool split = false;
        [loop] for (int j=0;j<samples;j++) {
            float sampleT = t+(j+offset)*ds;
            float cellEnd = t+(j+1)*ds;
            // One density call site keeps FXC from inlining the whole weather
            // model twice. k = -1 probes the cell. A hit can replace that
            // probe with a short integration over the entry or the cell.
            bool entered = false;
            float segStart = sampleT, sub = ds;
            int count = 0;
            [loop] for (int k=-1;k<count;k++) {
                bool first = k<0;
                float pos = first ? sampleT : segStart+(k+cameraPhase(-segStart,sub,cameraNoise))*sub;
                float3 x = p+d*pos;
                // Entry probes span the previous empty point. Interior
                // refinement uses the original weather sample throughout.
                float weatherT = entered ? pos : sampleT;
                FlightWeather wk = intervalWeather(wa,wb,curve,(weatherT-ta)*invSpan);
                float fineK = needFine ? viewDetail(pos,sub,pixelAngle) : 0;
                float local = density(x,flightHeight(x,pos,slope,height),wk,fineK,cell);
                ++cameraProbes;
#ifdef ASVC_PROBE_STATS
                emptyProbes += local<=0 ? 1u : 0u;
                refinedProbes += first ? 0u : 1u;
#endif
                if (first) {
                    if (local<=0) {
                        prevT = sampleT;
                        prevEmpty = true;
                        break;
                    }
                    entered = prevEmpty && transmission>.25 && ds>75*style.x;
                    prevEmpty = false;
                    // A finely subdivided rising crossing already samples the
                    // interior densely. Keep the entry search and reserve
                    // repeat probes for longer cells once inside the cloud.
                    float interiorStep = (100+115*thinCrossing)*style.x;
                    bool midRefine = transmission>.25 && ds>interiorStep && local*ds*layer.w>.105;
                    if (entered || midRefine) {
                        segStart = entered ? max(start, max(prevT, sampleT - 1.5*ds)) : t+j*ds;
                        float segSpan = entered ? max(ds, cellEnd - segStart) : ds;
                        count = entered ? (segSpan<240*style.x ? 3 : 4) : (ds<250*style.x ? 2 : 3);
#if defined(ASVC_REPLAY) && defined(ASVC_DISTANT_STEP)
                        if (coarse>.5 && count>2) count--;
#endif
                        sub = segSpan/count;
                        prevT = entered ? cellEnd : sampleT;
                        continue;
                    }
                    prevT = sampleT;
                }
                if (local>0) {
#ifdef ASVC_PROBE_STATS
                    ++integratedProbes;
#endif
                    float remain = 1-opacity;
                    float weight = remain*(1-exp(-local*sub*layer.w));
                    float lw = first ? weight*remain : weight*remain*remain;
                    travel += pos*weight;
                    litTravel += pos*lw;
#ifdef ASVC_REPLAY
                    litStorm += lw*(cell.convective/local);
#endif
                    litWeight += lw;
                    opacity += weight;
                    if (opacity>.96) break;
                }
            }
            if (transmission*(1-opacity)<cameraTermination) break;
            if (j+1<samples && splits<2 && transmission>.22 && opacity>0 &&
                (opacity>.96 || (entered && opacity>=.08) || opacity>=.38)) {
                stepEnd = cellEnd;
                split = true;
                splits++;
                break;
            }
            if (opacity>.96) break;
        }
        t = stepEnd;
        if (!split) idx++;
        if (opacity>0) {
            float hit = travel/opacity;
            float litHit = litWeight>1e-7 ? litTravel/litWeight : hit;
            float3 ql = p+d*litHit;
            float hl = altitude(ql);
            FlightWeather wl = intervalWeather(wa,wb,curve,(litHit-ta)*invSpan);
            float airPath = airColumn(height, length(ql)-eye.w, litHit, alongRay, rMid);
            radiance = lighting(ql,hl,wl,mu,airPath,litHit,cell,sunPhase,litStorm/max(litWeight,1e-7));
            float hitWeight = transmission*opacity;
            light += radiance*hitWeight;
            if (firstHit < 0) firstHit = hit;
            float dhHit = hit - firstHit;
            rangeSum += dhHit*hitWeight;
            range2Sum += dhHit*dhHit*hitWeight;
            float high = smoothstep(.82,1.16,hl);
            float remote = smoothstep(95000,220000,airPath);
            visibility += transmission*opacity*(1-.87*remote*(1-high));
            transmission *= 1-opacity;
            if (transmission < cameraTermination) break;
        }
    }
    float a = 1-transmission;
    if (firstHit >= 0 && a > 1e-5) {
        float meanOffset = rangeSum/a;
        float meanRange = firstHit + meanOffset;
        o.guide.z = meanRange;
        float var = max(0, range2Sum/a - meanOffset*meanOffset);
        o.guide.w = saturate(sqrt(var)/max(meanRange, 100));
    }
        // Estimate the unresolved opacity using the last lit interval.
        // Fade out above the cutoff to avoid contours along thin boundaries.
        float residual = saturate(1-.012/cameraTermination)*transmission;
        float tailOpacity = residual*(1-smoothstep(cameraTermination,2*cameraTermination,transmission));
        light += radiance*tailOpacity;
        visibility += tailOpacity*(visibility/max(a,1e-5));
        float3 c = light/max(a+tailOpacity,1e-5);
        float4 low = lerp(float4(display(c)*visibility,visibility),distant,farBlend);
        if (height < layer.x) low = air+low*(1-air.a);
        else low += air*(1-low.a);
        o.light = height > iceHeight() ? ice+low*(1-ice.a) : low+ice*(1-low.a);
        }
    }
    float castContrast = 1;
#ifdef ASVC_REPLAY
    // The shell entrance approaches zero on descent even when a bank is
    // hundreds of kilometres away. Keep its air column active below the
    // separate sky band's 1.5 km fade, right down to the surface.
    float airWeight = horizonSettings.z*(1-orbit.x);
    float veil = 0;
    [branch] if (airWeight>0 && o.light.a>0) {
        float range = o.guide.z;
        if (bankRange>0) range = range>0 ? lerp(range,bankRange,farBlend) : bankRange;
        if (ice.a>0) range = lerp(range,iceRange,saturate(ice.a/o.light.a));
        float grazing = 1-smoothstep(.10,.24,abs(alongRay)/length(p));
        float weight = airWeight*grazing*smoothstep(65000,165000,range);
        [branch] if (weight>0) veil = weight*(1-cloudAirTransmission(height,p,d,range));
    }
    if ((limb>0 || veil>0) && o.light.a>0) {
        float e = dot(normalize(p+d*limbRange),sun.xyz);
        float3 sky = display(replayHazeCol(e,dot(d,sun.xyz))*smoothstep(-.10,.13,e)+.003);
        if (airWeight>0) {
            float4 scatter = skyAlong(d,dot(normalize(p),d),horizonCos(eye.w,length(p)));
            sky = lerp(sky,scatter.rgb,airWeight);
        }
        // In-scatter replaces contrast without thinning the cloud again.
        o.light.rgb = lerp(o.light.rgb,sky*o.light.a,max(.48*limb,veil));
        o.light *= 1-horizonSettings.x*limb;
    }
    // Surface shadows lose contrast sooner than the bank above them.
    castContrast = 1-smoothstep(.03,.96,limb);
#endif
    // Single lexical shadowAt() call site keeps FXC bytecode and VGPR count low.
    // Skip under opaque clouds where (1 - sum.a) hides the ground shadow anyway.
    [branch] if (castContrast>0 && surface < 1e8 && sun.w>0 && (style.w==3 || o.light.a<.99)) {
        float3 gPos = p+d*surface;
        o.guide.y = castContrast * shadowAt(gPos) * exp(-airColumn(height, length(gPos)-eye.w, surface, alongRay, rMid)/46000) * (1-.72*farBlend);
    }
    // Reuse variance only for the diagnostic, which bypasses reprojection.
    if (foregroundFX.y==2) o.guide.w = cameraProbes;
#ifdef ASVC_PROBE_STATS
    // The count overlay bypasses history. Only the harness reads this target.
    if (foregroundFX.y==2)
        o.guide = float4(emptyProbes,refinedProbes,integratedProbes,cameraProbes);
#endif
    return o;
}

#if defined(ASVC_REPLAY) && !defined(ASVC_EARTH_PROFILE)
struct StockParticle {
    float4 center; // camera xyz (target Y sign applied), diameter
    float4 color;
    float4 axes; // cos, sin, target Y sign, additive
};
StructuredBuffer<StockParticle> stockParticles : register(t31);
float2 stockScale() { return float2(length(dx.xyz),length(dy.xyz)); }

// The two supported legacy Unity materials share premultiplied blending.
// Flame adds energy without covering the background.
Texture2D<float4> stockFront : register(t32);
Texture2D<float4> stockSmoke : register(t33);
Texture2D<float4> stockFire : register(t34);
struct StockVertex {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation float4 tint : TEXCOORD1;
    nointerpolation float4 front : TEXCOORD2;
    nointerpolation float additive : TEXCOORD3;
};
StockVertex StockVS(uint id : SV_VertexID, uint i : SV_InstanceID) {
    StockParticle p = stockParticles[i];
    StockVertex v;
    v.uv = float2(id&1,(id>>1)&1);
    float2 q = v.uv-.5;
    float2 a = p.axes.xy;
    float2 offset = float2(dot(q,a),dot(q,float2(-a.y,a.x))*p.axes.z);
    float z = p.center.z;
    v.pos = float4((p.center.xy+p.center.w*offset)/stockScale()-jitter.xy*z,dx.w*((dy.w-z)/(dy.w-dx.w)),z);
    v.tint = p.color;
    v.additive = p.axes.w;
    v.front = stockFront.Load(int3(i%64,i/64,0));
    return v;
}
float4 StockPS(StockVertex v) : SV_Target {
    float4 fx = v.tint * (v.additive ? stockFire.Sample(wrapLinear,v.uv) : stockSmoke.Sample(wrapLinear,v.uv));
    float a = saturate(fx.a);
    float cover = v.additive ? 0 : a;
    return float4((1-v.front.a)*fx.rgb*a + cover*v.front.rgb,cover);
}

#endif

Result March(Raster r) {
#if defined(ASVC_REPLAY) && !defined(ASVC_EARTH_PROFILE)
    // Reuse the flight integrator and its lighting resources. A negative
    // count marks a compact 64-wide target, one texel per visible particle.
    float endpoint = 0;
    [branch] if (foregroundFX.x<0) {
        uint i = uint(r.pos.y)*64 + uint(r.pos.x);
        if (i>=-foregroundFX.x) discard;
        float3 c = stockParticles[i].center.xyz;
        endpoint = c.z;
        r.uv = saturate(.5 + float2(.5,-.5)*(c.xy/(c.z*stockScale())-jitter.xy));
        r.pos.xy = r.uv*target.xy;
    } else
#endif
    if (orbit.z>1) {
        int2 stride = updatePitch();
        float2 size = ceil(target.xy/options.x);
        r.pos.xy = min(int2(r.pos.xy)*stride+updateOffset(stride.x),int2(size)-1)+.5;
        r.uv = r.pos.xy/size;
    }
#if defined(ASVC_REPLAY) && !defined(ASVC_EARTH_PROFILE)
    [branch] if (endpoint==0) endpoint=flightDepth(int2(r.uv*target.xy));
    return VolumeTo(r,endpoint);
#else
    return VolumeTo(r,flightDepth(int2(r.uv*target.xy)));
#endif
}

#ifdef ASVC_REPLAY
Result MarchReplay(Raster r) {
    marchWeather = 1;
    return March(r);
}

// A replay provider may stay loaded while viewing another body.
Result MarchLocal(Raster r) {
    marchWeather = -1;
    return March(r);
}
#endif

Result BlendOrbit(Raster r) {
    int3 p = int3(int2(r.pos.xy), 0);
    Result v;
    v.light = cloud.Load(p);
    v.guide = info.Load(p);
    float4 shellLight = history.Load(p);
    float4 shellGuide = ranges.Load(p);
    v.light = lerp(v.light, shellLight, orbit.x);
    v.guide.y = lerp(v.guide.y, shellGuide.y, orbit.x);
    // Zero is a missing hit, not a point at the eye. Interpolating
    // it would pull kilometre-scale ranges down to metres at either
    // end of the blend, invalidating history even in light wind.
    v.guide.z = v.guide.z>0 && shellGuide.z>0
        ? lerp(v.guide.z, shellGuide.z, orbit.x) : max(v.guide.z, shellGuide.z);
    v.guide.w *= 1-orbit.x;
    return v;
}

// Bilinear reprojection applied repeatedly softens silhouettes during
// slow pans. Approximate separable Catmull-Rom with the centre and four
// side lobes, normalizing the five weights to preserve uniform colours.
float4 sampleHistory(float2 uv,float2 size) {
    float2 p=uv*size-.5;
    float2 b=floor(p);
    float2 f=p-b;
    float2 a=-.5*f*(1-f)*(1-f);
    float2 c=-.5*f*f*(1-f);
    float2 m=1-a-c;
    float2 u=(b+.5+f*(.5+f*(2-1.5*f))/m)/size;
    float2 l=max(.5,b-.5)/size;
    float2 h=min(size-.5,b+2.5)/size;
    float4 sum=history.SampleLevel(wrapLinear,u,0)*(m.x*m.y);
    sum+=history.SampleLevel(wrapLinear,float2(l.x,u.y),0)*(a.x*m.y);
    sum+=history.SampleLevel(wrapLinear,float2(h.x,u.y),0)*(c.x*m.y);
    sum+=history.SampleLevel(wrapLinear,float2(u.x,l.y),0)*(a.y*m.x);
    sum+=history.SampleLevel(wrapLinear,float2(u.x,h.y),0)*(c.y*m.x);
    return max(0,sum/(m.x+m.y-m.x*m.y));
}

// Separable 5-tap Catmull-Rom reconstruction for the shadow history channel
// (ranges.y) when sub-pixel projection jitter shifts the reprojection UV.
float sampleShadowHistory(float2 uv,float2 size) {
    float2 p=uv*size-.5;
    float2 b=floor(p);
    float2 f=p-b;
    float2 a=-.5*f*(1-f)*(1-f);
    float2 c=-.5*f*f*(1-f);
    float2 m=1-a-c;
    float2 u=(b+.5+f*(.5+f*(2-1.5*f))/m)/size;
    float2 l=max(.5,b-.5)/size;
    float2 h=min(size-.5,b+2.5)/size;
    float sum=ranges.SampleLevel(wrapLinear,u,0).y*(m.x*m.y);
    sum+=ranges.SampleLevel(wrapLinear,float2(l.x,u.y),0).y*(a.x*m.y);
    sum+=ranges.SampleLevel(wrapLinear,float2(h.x,u.y),0).y*(c.x*m.y);
    sum+=ranges.SampleLevel(wrapLinear,float2(u.x,l.y),0).y*(a.y*m.x);
    sum+=ranges.SampleLevel(wrapLinear,float2(u.x,h.y),0).y*(c.y*m.x);
    return saturate(sum/(m.x+m.y-m.x*m.y));
}

// The ground and the cloud above it have different parallax. Keep the
// last measured shadow between sparse updates, even under clear sky.
float previousShadow(float2 uv, float2 size, float depthZ, float fallback) {
    float3 d = rayAt(uv);
    float t = surfaceDistance(eye.xyz,d,depthZ);
    if (t>=1e8) return 0;
    float3 v = (eye.xyz-oldEye.xyz)+d*t;
    float forward = dot(v,oldLook.xyz);
    if (forward<=0) return fallback;
    float2 ndc = float2(dot(v,oldDx.xyz)/dot(oldDx.xyz,oldDx.xyz),
                        dot(v,oldDy.xyz)/dot(oldDy.xyz,oldDy.xyz))/forward - jitter.zw;
    if (any(abs(ndc)>1-1/size)) return fallback;
    float2 sUV = ndc*float2(.5,-.5)+.5;
    float oldDepth = ranges.Load(int3(clamp(int2(sUV*size),0,int2(size)-1),0)).x;
    float oldShade = ranges.SampleLevel(wrapLinear,sUV,0).y;
    // A missing depth sample still receives shadows on the planet sphere.
    float expected = depthZ>=1e8 ? depthZ : forward;
    if (abs(oldDepth-expected)>=.08*expected) return fallback;
    if (any(jitter.xy!=jitter.zw) && length((sUV-uv)*size)>.005)
        oldShade = saturate(oldShade + clamp(sampleShadowHistory(sUV,size)-oldShade,-.025,.025));
    return oldShade;
}

// Fractional stride tags retain the same integer 2x2 trace lattice.
bool fastDolly() { return orbit.z==2.75; }
bool proceduralDolly() { return orbit.z==2.25 || fastDolly(); }

Result Accumulate(Raster r) {
    int2 pixel = int2(r.pos.xy);
    float2 size = ceil(target.xy/options.x);
    int2 extent = int2(size);
    int2 center = pixel;
    bool fresh = true;
    float2 residualPixel = 0;
    if (orbit.z>1) {
        int2 stride = updatePitch();
        int2 offset = updateOffset(stride.x);
        extent = (extent+stride-1)/stride;
        float2 at = float2(pixel-offset)/stride;
        center = clamp(int2(floor(at+.5)),0,extent-1);
        residualPixel = at-center;
        fresh = all(pixel==min(center*stride+offset,int2(size)-1));
    }
    float4 guide = info.Load(int3(center,0));
    float spread = guide.w;
    guide.w = fresh ? 1 : 0;
    float4 current = cloud.Load(int3(center,0));
    Result o;
    o.light = current;
    o.guide = guide;
    // Use the exact compact-grid mapping above, including partial edge tiles.
    // The density view expands the nearest current ray across its footprint.
    [branch] if (foregroundFX.y>0) {
        if (foregroundFX.y==2) {
            // Plasma in display RGB, one stop per 16 probes. Match DrawProbeScale.
            static const float3 plasma[9] = {
                float3(13,8,135), float3(76,2,161), float3(126,3,168),
                float3(170,35,149), float3(204,71,120), float3(230,108,92),
                float3(248,149,64), float3(253,196,39), float3(240,249,33)
            };
            float u = clamp(spread/16,0,8);
            int i = min((int)u,7);
            float3 rgb = lerp(plasma[i],plasma[i+1],u-i)/255;
            // Bypass the cloud tone curve and scene blend for quantitative colors.
            if (options.y>=.5 || target.w>=.5) rgb = pow(rgb,2.2);
            o.light = spread<.5 ? float4(.72*display(float3(.025,.045,.1))+.28*current.rgb,.72+.28*current.a)
                                : float4(rgb,1);
            return o;
        }
        float3 tint = fresh ? float3(.08,1,.65) : float3(.035,.055,.12);
        o.light = float4(.72*display(tint)+.28*current.rgb,.72+.28*current.a);
        return o;
    }
    float smoothing = 0;
#ifdef ASVC_REPLAY
    // Above the deck, smooth noisy samples when translation spans several
    // trace pixels at ground level. The previous view may have little overlap.
    // Include cuts, where the previous camera is unavailable.
    float height = length(eye.xyz)-eye.w;
    float pitch = 2*height*length(dy.xyz)/size.y;
    float pixels = temporal.x>0 ? length(eye.xyz-oldEye.xyz)/max(1,pitch) : 10;
    smoothing = smoothstep(ceiling(),2*ceiling(),height)*smoothstep(2,10,pixels)
              * (1-smoothstep(32,64,style.y))*(1-orbit.x);
#endif
    // On a cut, missing pixels still need this frame's spatial fallback.
    if (temporal.x==0 && fresh && smoothing==0) return o;
    // Rapid travel leaves fewer aligned observations. Keep the nearest
    // traced pair sharp when interpolating between rows or columns.
    float kernel = fastDolly() ? 6 : 3;
#ifdef ASVC_REPLAY
    // Use the same footprint for traced and reconstructed pixels. A
    // rotating 2x2 grid otherwise flashes as a thin bank passes through
    // the centre tap. Keep the narrow kernel on misses and close hits.
    float blur = 0;
    if (orbit.z==2 && horizonSettings.y>0) {
        float slope = abs(dot(normalize(eye.xyz),rayAt(r.uv)));
        float bankPitch = guide.z*2*length(dy.xyz)/size.y;
        blur = smoothstep(120000,240000,guide.z)*smoothstep(90,210,bankPitch)
             * (1-smoothstep(.10,.20,slope))*horizonSettings.y;
        kernel = lerp(3,.5,blur);
    }
#endif
    float4 estimate=0;
    float2 guides=0;
    float spreadSum=0;
    float rangeWeight=0;
    float shadeTotal=0;
    float total=0;
    // Match March's centre calculation exactly. Interpolated UVs
    // round to opposite sides of an integer texel at even divisors.
    if (!fresh) guide.x=flightDepth(int2(((float2(pixel)+.5)/size)*target.xy));
    // A thin cloud can fall between samples. Track the nearest hit
    // separately for reprojection when the central ray misses.
    float4 lo=current, hi=current;
    float nearest=1e10;
    float3 residual=0;
    float support=0;
#ifdef ASVC_REPLAY
    float4 spatialSum=0;
    float filterWeight=0;
    // Compact-grid samples are already farther apart on screen.
    float falloff = orbit.z>=2 ? 1.45 : .48;
#endif
    [unroll] for(int j=-1;j<=1;j++) [unroll] for(int i=-1;i<=1;i++) {
        int2 q = clamp(center+int2(i,j),0,extent-1);
        float4 c = cloud.Load(int3(q,0));
        // Suppress isolated lighting noise inside opaque cloud. Only
        // accept neighbours of similar radiance and opacity, keeping
        // silhouettes and high-contrast silver edges out of the filter.
        float4 diff = c-current;
        float weight = exp2(-dot(diff,diff)*32);
        residual += diff.rgb*weight;
        support += weight;
        lo=min(lo,c);
        hi=max(hi,c);
        float4 sampleGuide=info.Load(int3(q,0));
        float range=sampleGuide.z;
        // Spatial fallback for a newly uncovered pixel. Reject samples
        // on the opposite side of a depth discontinuity, even on a cut.
        float2 delta = float2(i,j)-residualPixel;
        float k = exp2(-kernel*dot(delta,delta));
        // A sky/terrain discontinuity behind a cloud or across the distant planet
        // limb does not invalidate the cloud; rejecting empty sky above the limb
        // would give a lower cloud neighbour 100% weight and clone it into clear sky.
        float zLow = min(sampleGuide.x,guide.x);
        bool sameDepth = abs(sampleGuide.x-guide.x)<=.08*zLow;
        bool inFront = zLow>80000 || (range>0 && range<.75*zLow);
        float ck = (sameDepth || inFront) ? k : 0;
        estimate += ck*c;
#ifdef ASVC_REPLAY
        float spatial = (sameDepth || inFront) ? exp2(-falloff*dot(delta,delta)) : 0;
        spatialSum += spatial*c;
        filterWeight += spatial;
#endif
        float sk = (sameDepth ? k : 0)*(style.w==3 ? 1 : 1-smoothstep(.95,.995,c.a));
        guides.x += sk*sampleGuide.y;
        guides.y += ck*sampleGuide.z;
        shadeTotal += sk;
        if (range>0) { spreadSum+=ck*sampleGuide.w; rangeWeight+=ck; }
        total += ck;
        if (range>0) nearest=min(nearest,range);
    }
    if (temporal.x>0) current.rgb += residual*(.87*smoothstep(.74,.99,current.a)/support);
#ifdef ASVC_REPLAY
    if (fresh && blur>0 && total>.0001)
        current = lerp(current,estimate/total,blur);
#endif
    if (!fresh) {
        if (total<.0001) {
            // A steep depth gradient at the limb can reject every sparse
            // neighbour. Leave the fallback empty but still check history.
            current=0;
            guide.yz=0;
            spread=0;
            nearest=1e10;
        } else {
            current = estimate/total;
            // A miss has zero opacity but no measured distance. Counting
            // its weight in the range average puts distant wisps next to
            // the camera and triggers a false parallax rejection in wind.
            guide.y = shadeTotal>.0001 ? guides.x/shadeTotal : 0;
            guide.z = rangeWeight>.0001 ? guides.y/rangeWeight : 0;
            spread = rangeWeight>.0001 ? spreadSum/rangeWeight : 0;
        }
        if (sun.w>0 && temporal.x>0)
            guide.y = previousShadow(r.uv,size,guide.x,guide.y);
        o.guide = guide;
    }
#ifdef ASVC_REPLAY
    // Share the same footprint between traced and interpolated pixels.
    // The sparse grid changes phase during a dolly. Switching kernels
    // at high contrast makes frayed edges pulse as they cross a tap.
    float4 span = hi-lo;
    float contrast = max(span.a,max(span.r,max(span.g,span.b)));
    if (smoothing>0 && total>.0001)
        current = lerp(current,spatialSum/filterWeight,smoothing*
                       (orbit.z==2 ? 1 : 1-smoothstep(.24,.68,contrast)));
#endif
    o.light = current;
    if (temporal.x==0) return o;
    // Above the shell and in the flight/orbit blend, the ice veil and distant
    // deck can be visible even where the volume has no density hit.
    // Reproject them at the near shell, including clear observations
    // just outside its tangent. Otherwise the rotating grid is visible.
    bool sparse = orbit.z>=3 || (orbit.z>=2 && orbit.x>0);
    if ((orbit.x>0 || (sparse && length(eye.xyz)>eye.w+iceHeight())) && guide.x>30000) {
        float3 ray = rayAt(r.uv);
        float nearShell = crossings(eye.xyz,ray,eye.w+iceHeight()).x;
        float t = min(nearShell,-dot(eye.xyz,ray));
        // The near shell also bounds interpolated ranges on sparse
        // pixels that straddle the silhouette.
        if (t>0 && t*dot(ray,look.xyz)<guide.x && guide.z<t) {
            guide.z=t;
            o.guide.z=t;
        }
    }
    bool reuseRange = sparse;
#ifdef ASVC_REPLAY
    // Low RSS chase-camera zooms move the eye along the view axis.
    // A thin bank can miss a whole phase of the 2x2 grid. Retain its
    // range for reprojection, without relaxing the scene depth tests.
    float bankMotion = 0;
    if (orbit.z==2 && eye.w>6300000 && height<2000 && style.y<64 && guide.x>30000) {
        float3 travel = eye.xyz-oldEye.xyz;
        float axial = abs(dot(travel,look.xyz));
        float slope = abs(dot(normalize(eye.xyz),rayAt(r.uv)));
        bankMotion = smoothstep(30,100,axial)*smoothstep(.94,.99,axial/max(1,length(travel)))
                   * (1-smoothstep(1000,2000,height))*(1-smoothstep(32,64,style.y))
                   * (1-smoothstep(.06,.14,slope))*(1-smoothstep(4,28,flightDelta.w));
        reuseRange = reuseRange || bankMotion>0;
    }
#endif
    // For a sparse sky ray with no nearby cloud, fall back to the
    // previous range as a reprojection estimate.
    if (guide.z<=0) {
        if (reuseRange && (nearest>=1e10 || nearest*dot(rayAt(r.uv),look.xyz)>guide.x)) {
            float last = ranges.Load(int3(pixel,0)).z;
            if (last<=0) return o;
            nearest = last;
        }
        if (nearest>=1e10 || nearest*dot(rayAt(r.uv),look.xyz)>guide.x) return o;
        guide.z=nearest;
        o.guide.z=nearest;
    }

    // Both cameras are in the moving weather frame. Subtract their origins
    // before adding the hit vector to retain precision near RSS Earth.
    float3 shift = eye.xyz-oldEye.xyz;
#ifdef ASVC_REPLAY
    shift -= flightDelta.xyz;
#endif
    float3 v = shift + rayAt(r.uv)*guide.z;
    float forward = dot(v,oldLook.xyz);
    if (forward<=0) return o;
    float2 ndc = float2(dot(v,oldDx.xyz)/dot(oldDx.xyz,oldDx.xyz),
                        dot(v,oldDy.xyz)/dot(oldDy.xyz,oldDy.xyz))/forward - jitter.zw;
    float2 uv = ndc*float2(.5,-.5)+.5;
    // A stationary outer texel reprojects onto the half-texel cutoff.
    // Allow .001 texel of roundoff, then clamp so wrapLinear cannot
    // pick up history from the opposite side of the screen.
    if (any(abs(ndc)>=1-.998/size)) return o;
    uv = clamp(uv,.5/size,1-.5/size);
    float4 old = ranges.Load(int3(int2(uv*size),0));
    // Never reuse sky through a spacecraft or a newly uncovered surface.
    if (old.z<=0) return o;
    bool sameSurface = abs(old.x-guide.x)<=.08*min(old.x,guide.x);
    // As the limb moves behind a bank, scene depth can jump between
    // sky and ocean. Keep the bank only if it clears both surfaces.
    float zNear = min(old.x,guide.x);
    bool distant = zNear>30000;
    if (!sameSurface && !(sparse && distant &&
        (zNear>80000 || max(old.z,guide.z)*dot(rayAt(r.uv),look.xyz)<.95*zNear))) return o;
    float mismatch = abs(old.z-length(v))/max(100,min(old.z,guide.z));
    float parallax = length(shift)*size.y/max(100,guide.z*length(dy.xyz));
    float confidence = 1-smoothstep(.12,.75,mismatch*saturate(parallax*.5));
    // A single optical centroid cannot follow both the front and back
    // of a translucent or multi-layer bank during translation. Opaque
    // single-surface clouds have exact reprojection; only split when translucent or dispersed.
    float separation = max(parallax*(1-smoothstep(.35,.96,current.a)), parallax*spread*1.5);
    float refresh = smoothstep(1.5,12,separation);
    confidence *= 1-.86*refresh;
    float motion = length((uv-r.uv)*size);
    float fovDelta = abs(1 - length(dy.xyz)/max(1e-6,length(oldDy.xyz)));
    // Fast translation shortens the range history even where we reuse
    // cloud light. Keep cubic reconstruction there to preserve fine detail.
    bool smoothZoom = (smoothing>.5 || proceduralDolly()) && distant;
    // The centre passed the depth check, but filtering can still pull a
    // tower or vessel into the sky. Test the full cubic footprint, including
    // its outer lobes. At an edge reuse only the validated centre texel.
    bool cubic = (orbit.z>=2 || any(jitter.xy!=jitter.zw)) && motion>.005 && (old.w>=1.25 || smoothZoom) && (old.z<.8*old.x || distant);
    bool edge = false;
    [branch] if (motion>.005 && orbit.x==0) {
        float4 z;
        [branch] if (cubic) {
            float2 at = (clamp(floor(uv*size-.5),1,size-3)+1)/size;
            z = min(min(ranges.GatherRed(wrapLinear,at,int2(-1,-1)),ranges.GatherRed(wrapLinear,at,int2(1,-1))),
                    min(ranges.GatherRed(wrapLinear,at,int2(-1, 1)),ranges.GatherRed(wrapLinear,at,int2(1, 1))));
        } else z = ranges.GatherRed(wrapLinear,uv);
        float nearestZ = min(min(z.x,z.y),min(z.z,z.w));
        edge = nearestZ < min(30000,min(.92*old.x,forward));
    }
    float4 prior = edge ? history.Load(int3(int2(uv*size),0)) : history.SampleLevel(wrapLinear,uv,0);
    [branch] if (cubic && !edge) {
        float4 filtered = sampleHistory(uv,size);
        // Limit ringing and keep empty pixels transparent.
        prior += clamp(filtered-prior,-.025,.025);
        prior = prior.a>0 ? prior/max(1,prior.a) : 0;
    }

    // Bound the old sample by today's neighbourhood when translation causes
    // foreground lobes to shift independently of clouds behind them.
    // Keep light damping on pure rotation so cubic sharpening cannot ring.
    float trust = orbit.z>=2 ? (1-smoothstep(.25,2.5,parallax))*(1-.15*smoothstep(.05,.5,motion)) : 0;
#ifdef ASVC_REPLAY
    trust = max(trust,bankMotion*smoothstep(20000,50000,guide.z)*confidence);
    if (flightDelta.w>2.0)
        trust *= 1-smoothstep(4.0, 28.0, flightDelta.w);
#endif
    prior = lerp(clamp(prior,lo-.025,hi+.025),prior,trust);
    // Under translation, viewing geometry and lighting evolve along the ray
    // even on opaque clouds. Shorten the history window so fresh rays converge
    // quickly without forcing non-fresh pixels onto blurry spatial fallbacks.
    float drift = parallax*(1+3*spread) + fovDelta*28;
    float translate = smoothstep(.35,2.2,drift);
    float maxAge = lerp(temporal.x,.85,translate);
    // A spatial fallback (old.w == 0) must not poison translated clouds; under
    // pure rotation keep a 50% prior weight on the first fresh hit to avoid pops.
    float priorBase = old.w>0 ? old.w : (1-translate);
    float priorCount = min(maxAge,priorBase)*confidence;
    float weight = priorCount/(priorCount+1);
    o.guide.w = min(9.0,priorCount+1);
    if (!fresh) {
        // Keep non-fresh pixels temporally stable while waiting for a fresh ray,
        // without inventing fake observation count (old.w stays 0 until hit).
        weight = confidence;
        o.guide.w = old.w*confidence;
        o.guide.z = lerp(guide.z,max(0,old.z-dot(shift,rayAt(r.uv))),weight);
    }
#ifdef ASVC_REPLAY
    // Translation along a ray preserves its projection. Estimate
    // how many trace pixels a depth error could move it sideways instead.
    // Keep the original range update so old depth cannot reinforce itself.
    if ((smoothing>0 || bankMotion>0) && distant) {
        float3 ray = rayAt(r.uv);
        float transverse = length(cross(ray,shift))*size.y/max(1,2*forward*length(oldDy.xyz));
        float uncertainty = transverse*max(spread,mismatch);
        // Axial travel can be large even when the projected bank
        // barely moves. Prefer history only for well-aligned distant hits.
        float stable = bankMotion*smoothstep(8000,25000,guide.z)
                     * (1-smoothstep(.75,3.5,uncertainty));
        weight = max(weight,stable*(fresh ? .85 : .93));
        float4 change = abs(current-prior);
        float disagreement = max(max(change.r,change.g),max(change.b,change.a));
        // Avoid increasing history weight for conflicting colours or
        // opacity even when two layers have the same optical centroid.
        float reuse = (1-smoothstep(.85,3.5,uncertainty))*(1-smoothstep(.12,.38,disagreement));
        weight = max(weight,smoothing*reuse*(fresh ? .82 : .90));
    }
#endif
    if (proceduralDolly() && distant) {
        // Axial motion near the centre causes little screen displacement.
        // Keep edge detail there, but shorten history for close clouds and
        // reject mismatched silhouettes when their projected ranges diverge.
        float travel = smoothstep(.025,.08,length(shift)/guide.z);
        float conflict = smoothstep(.10,.36,abs(prior.a-current.a))
                       * smoothstep(.25,1.5,motion*mismatch);
        // Keep the two history weights close enough that bright edges
        // don't show the rotating lattice. Drop history faster up close.
        weight = fastDolly() ? (fresh ? .54 : .81)*(1-.90*travel)
                             : (fresh ? .40 : .77)*(1-.80*travel);
        weight *= 1-.95*conflict;
    }
    o.light = lerp(current,prior,weight);
    return o;
}

float4 composite(float4 sum,float shade,float z,float2 uv) {
    if (style.w==1) return float4(sum.aaa,1);
    if (style.w==2) return float4((saturate(log2(max(1,z))/20)).xxx,1);
    if (style.w==3) return float4(shade.xxx,1);
    if (style.w==4) return float4(rayAt(uv)*.5+.5,1);
#ifdef ASVC_REPLAY
    // Replace the most opaque part of the horizon behind the clouds.
    // Limit the near side by scene depth, and leave the solar disc to KSP.
    [branch] if (horizonSettings.y>0 && sum.a<1) {
        float3 dir = rayAt(uv);
        float mu = dot(normalize(eye.xyz),dir);
        float tangent = horizonCos(eye.w,length(eye.xyz));
        float offset = mu-tangent;
        float belt = 1-smoothstep(0,offset<0 ? .065 : .16,abs(offset));
        belt *= smoothstep(18000,90000,surfaceDistance(eye.xyz,dir,z));
        belt *= 1-smoothstep(.99990,.99999,dot(dir,sun.xyz));
        [branch] if (belt>0) {
            float4 scatter = skyAlong(dir,mu,tangent);
            float a = horizonSettings.y*belt*scatter.a;
            sum += float4(scatter.rgb,1)*(a*(1-sum.a));
        }
    }
#endif
    [branch] if (options.z>0 || shade>0) {
        // Fill the gap between the stock, unfogged terrain and the sky at the
        // limb. Integrate only the last few kilometres of dense lower atmosphere.
        float3 d = rayAt(uv);
        float t = surfaceDistance(eye.xyz,d,z);
        // A long grazing path through the lower atmosphere obscures the
        // surface contrast. Fade the volume shadow only, preserving the
        // orbital pass and the opacity of the cloud in front of the sky.
        float highAlt = smoothstep(layer.y,ceiling()+4000,length(eye.xyz)-eye.w);
        if (shade>0 && t>150000 && orbit.x<1 && highAlt>0) {
            float cosine = saturate(-dot(normalize(eye.xyz+d*t),d));
            shade *= lerp(1,smoothstep(0,.20,cosine),(1-orbit.x)*highAlt*smoothstep(150000,480000,t));
        }
        [branch] if (options.z>0) {
            // Continue haze above the limb along the tangent to avoid a hard cutoff.
            float closest = max(0,-dot(eye.xyz,d));
            float tangentHeight = max(0,length(eye.xyz+d*closest)-eye.w);
            // Stock sky rays looking up still traverse the haze layer. Integrate
            // that part behind the clouds, then the nearer path over the result.
            float altitudeEye = length(eye.xyz)-eye.w;
            if (t>closest+1700 && altitudeEye<14500) {
                float3 up = normalize(eye.xyz);
                float toSun = saturate(dot(d,sun.xyz));
                float e = dot(up,sun.xyz);
                float horizon = exp(-4.4*max(0,dot(up,d)));
                float twilight = 1-smoothstep(.025,.27,e);
                float glare = pow(toSun,7);
                float3 dusk = lerp(float3(.025,.114,.243),float3(1.04,.37,.014),horizon*horizon);
                float3 tint = lerp(float3(.54,.68,.87),dusk,twilight);
                tint += glare*float3(.48,.26,.105);
                float a = (.48*horizon+.34*glare+.27*twilight)*smoothstep(-.105,.10,e);
                a *= options.z*(1-smoothstep(0,14500,altitudeEye))*smoothstep(1700,32000,t-closest);
                sum += float4(display(tint),1)*(a*(1-sum.a));
            }
            t = min(t, closest);
            if (t>1700 && tangentHeight<7500) {
                float3 p = eye.xyz+d*t;
                float3 n = normalize(p);
                float airStart = max(0,crossings(eye.xyz,d,eye.w+7500).x);
                float distance = max(0,t-airStart);
                float e = dot(n,sun.xyz);
                float3 sky = lerp(float3(.98,.48,.23),float3(.53,.73,.97),smoothstep(-.05,.26,e));
                float a = smoothstep(-.09,.12,e)*(1-exp(-distance/46000))*smoothstep(1700,8500,t);
                a *= (1-smoothstep(0,7500,tangentHeight))*options.z*(.65+.25*smoothstep(15000,80000,distance))*(1-.8*sum.a);
                sum = sum*(1-a) + float4(display(sky),1)*a;
            }
        }
        // Ground shadows attenuate the terrain behind the air column.
        sum.a += (1-sum.a)*shade;
    }
    return sum;
}

// Transparent FX already in camera color transform background B to F+T*B.
// Replay over black to measure F, and over white to recover T even when
// the particle shader masks alpha writes. For premultiplied clouds (C,a)
// output T*C+a*F. Hardware adds (1-a)*(F+T*B), giving F+T*(C+(1-a)*B).
float4 behindEffects(float4 result, int2 pixel) {
    [branch] if (foregroundFX.x>0 && result.a>0) {
        float3 fx = exhaust.Load(int3(pixel,0)).rgb;
        [branch] if (foregroundFX.x>1)
            result.rgb *= saturate(fxOnWhite.Load(int3(pixel,0)).rgb-fx);
        result.rgb += result.a*fx;
    }
    return result;
}

float4 DirectOrbit(Raster r) : SV_Target {
    Result o = Orbit(r);
    return behindEffects(composite(o.light,o.guide.y,o.guide.x,r.uv),int2(r.pos.xy));
}

#ifdef ASVC_EARTH
// Diagnostic global equirectangular cloud atlas view (style.w == 7) — samples the baked 8192x4096 atlas!
float4 GlobalAtlas(Raster r) : SV_Target {
#ifdef ASVC_REPLAY
    // Project the semantic column onto the body under the cursor. In
    // flight use visible terrain when it is above the reference sphere.
    [branch] if (style.w==6) {
        float3 d = rayAt(r.uv);
        float t = crossings(eye.xyz,d,eye.w).x;
        float z = sceneZ(int2(r.pos.xy));
        if (z<128 && look.w==0) return 0;
        if (look.w==0 && z<1e8) t = min(t,z/max(.001,dot(d,look.xyz)));
        if (t<=0 || t>=1e9 || orbit.w<=0) return 0;
        float3 gn = geographic(normalize(eye.xyz+t*d));
        float3 mask = float3(regionMask(gn,0),regionMask(gn,1),regionMask(gn,2));
        // Combine independently advected layers by their uncovered area.
        // Only the diagnostic quantizes. Density and orbit use soft gates.
        float3 f = float3(visibleCover(mask.r),visibleCover(mask.g),visibleCover(mask.b));
        float cover = 1-(1-f.r)*(1-f.g)*(1-f.b);
        float3 tint = max(mask.r,max(mask.g,mask.b)) <= .055 ? float3(.025,.045,.085) :
                      cover < .3125 ? float3(.08,.43,.95) :
                      cover < .5625 ? float3(.04,.87,.46) :
                      cover < .9375 ? float3(1,.52,.04) : float3(.97,.97,1);
        return float4(display(tint)*.88,.88);
    }
#endif
    float lon = (r.uv.x - .5) * 6.28318530718;
    float lat = (.5 - r.uv.y) * 3.14159265359;
    float cl = cos(lat);
    float3 gn = float3(cl * cos(lon), sin(lat), cl * sin(lon));
    float foot = max(3500.0, 40075000.0 * max(.2, cl) / max(1.0, target.x));
    float4 sL = replayAtlasRaw(gn, foot, 0);
    float4 sM = replayAtlasRaw(gn, foot, 1);
    float4 sH = replayAtlasRaw(gn, foot, 2);
    float4 s = float4(sL.r, sM.g, sH.b, max(sL.a, max(sM.a, sH.a)));
    float3 gE = normalize(cross(gn, float3(0,1,0)) + float3(0,0,1e-5));
    float3 gN = cross(gE, gn);
    float dM = clamp(foot * 1.15, 3500.0, 18000.0);
    float dA = dM / 6371000.0; // Earth-grid diagnostic
    float3 sunDir = normalize(gn * .78 - gE * .45 + gN * .42);
    float h0 = s.a * .70 + max(s.r, s.g) * .30;
    float4 sE = replayAtlasRaw(normalize(gn + gE * dA), foot, 0);
    float4 sN = replayAtlasRaw(normalize(gn + gN * dA), foot, 0);
    float hE = sE.a * .70 + max(sE.r, sE.g) * .30;
    float hN = sN.a * .70 + max(sN.r, sN.g) * .30;
    float3 n0 = normalize(gn - gE * ((hE - h0) * 3800.0 / dM) - gN * ((hN - h0) * 3800.0 / dM));
    float sl = clamp(dot(n0, sunDir) - dot(gn, sunDir), -.38, .38);

    float3 col = float3(.024, .054, .105);
    float3 c0 = float3(.97, .985, 1.0) * (.86 + .18 * s.a) * (1.0 + .68 * sl) * (1.0 - .28 * s.g);
    col = lerp(col, c0, s.r);
    float3 c1 = float3(.97, .985, 1.0) * (.88 + .16 * s.a) * (1.0 + .75 * sl);
    col = lerp(col, c1, s.g);
    float3 c2 = float3(.96, .985, 1.0) * (.94 + .18 * sl);
    col = lerp(col, c2, s.b);
    return float4(display(col), 1);
}
#endif

// Both reduced-resolution filters respect the same terrain boundaries.
void resolveTap(float z, float4 g, float4 sampleCloud, float k,
                inout float4 sum, inout float weight, inout float shade, inout float shadeWeight) {
    float delta = abs(z-g.x)/max(1,min(z,g.x));
    float surfaceWeight = k/(1+min(delta,1000)*24);
    float sw = surfaceWeight*(style.w==3 ? 1 : 1-smoothstep(.95,.995,sampleCloud.a));
    shade += sw*g.y;
    shadeWeight += sw;
    // When dense cloud sits well in front of both surfaces, a depth
    // discontinuity behind it should only affect the ground shadow.
    float zLow = min(z,g.x);
    float foreground = g.z>0 ? 1-smoothstep(.5,.75,g.z/max(1,zLow)) : 0;
    k = lerp(surfaceWeight,k,max(smoothstep(60000,100000,zLow),foreground*smoothstep(.65,.95,sampleCloud.a)));
    sum += k*sampleCloud;
    weight += k;
}

float4 Resolve(Raster r) : SV_Target {
    [branch] if (foregroundFX.y>0)
        return cloud.Load(int3(int2(r.uv*ceil(target.xy/options.x)),0));
    float z = sceneZ(int2(r.pos.xy));
    [branch] if (foregroundMask(int2(r.pos.xy),z)) {
        float height = length(eye.xyz)-eye.w;
#ifdef ASVC_REPLAY
        if (height<-256 || height>ceiling()+256) return 0;
#else
        if (height<layer.x-256 || height>ceiling()+256) return 0;
#endif
        float3 d = rayAt(r.uv);
        float path = z/max(.01,dot(look.xyz,d));
        float3 mid = eye.xyz+d*(.5*path);
        Cell localCell = emptyCell();
        float rho = density(mid,altitude(mid),weather(mid),true,localCell);
        // Local droplet extinction over a short path. Use the surrounding
        // bank as a source of diffuse light, without importing its opacity.
        float4 bank = cloud.SampleLevel(wrapLinear,r.uv,0);
        float a = 1-exp(-max(0,rho)*path*layer.w*6);
        return float4(bank.rgb/max(.02,bank.a)*a,a);
    }
    float2 size = ceil(target.xy/options.x);
    if (style.w==5) return cloud.Load(int3(int2(r.uv*size),0));
    float2 f = r.uv*size-.5;
    int2 center = int2(floor(f+.5));
    float2 uv = f-center;
    float4 sum=0;
    float weight=0;
    float shade=0, shadeWeight=0;
    int2 maxPix = int2(size)-1;
    [branch] if (options.x==1) {
        float4 inner=0;
        float innerWeight=0;
        float2 gradient=0;
        float second=0;
        // Cover a similar screen area at either resolution. At full size a
        // wider kernel removes isolated bright samples on nearby opaque walls.
        // The orbital deck already averages over the projected footprint.
        // Fade out the wide filter as the weather systems shrink on screen.
        float detail = smoothstep(540,1200,target.y);
        float full = lerp(lerp(.36,.42,detail),1.5,smoothstep(80000,480000,length(eye.xyz)-eye.w));
        // Fade the native reconstruction kernel to a single sample before
        // switching to the one-pass orbital shader.
        full = lerp(full,12,orbit.x);
        [loop] for(int j=-2;j<=2;j++) [loop] for(int i=-2;i<=2;i++) {
            int2 pix = clamp(center+int2(i,j),0,maxPix);
            float4 g = info.Load(int3(pix,0));
            float delta = abs(z-g.x)/max(1,min(z,g.x));
            float2 filter = float2(i,j)-uv;
            float4 sampleCloud = cloud.Load(int3(pix,0));
            float k = exp2(-full*dot(filter,filter));
            float surfaceWeight = k/(1+min(delta,1000)*24);
            float sw = surfaceWeight*(style.w==3 ? 1 : 1-smoothstep(.95,.995,sampleCloud.a));
            shade += sw*g.y;
            shadeWeight += sw;
            float zLow = min(z,g.x);
            float foreground = g.z>0 ? 1-smoothstep(.5,.75,g.z/max(1,zLow)) : 0;
            k = lerp(surfaceWeight,k,max(smoothstep(60000,100000,zLow),foreground*smoothstep(.65,.95,sampleCloud.a)));
            // A rim has a consistent direction across the footprint.
            // Randomly scattered highlights have variance but little
            // net slope. Only narrow the filter for coherent edges.
            float luma = dot(sampleCloud.rgb,float3(.21,.72,.07));
            gradient += filter*(k*luma);
            second += k*luma*luma;
            float tight = k*k*k;
            inner += tight*sampleCloud;
            innerWeight += tight;
            sum += k*sampleCloud;
            weight += k;
        }
        sum /= max(weight,1e-6);
        if (innerWeight>.001) {
            float avg = dot(sum.rgb,float3(.21,.72,.07));
            float variance = max(0,second/weight-avg*avg);
            float strength = dot(gradient,gradient)/(weight*weight);
            float coherence = smoothstep(.28,.98,strength/(.00021+variance));
            sum = lerp(sum,inner/innerWeight,coherence*detail*.8);
        }
    } else if (proceduralDolly()) {
        // A fixed footprint avoids widening opaque edges as sample age
        // changes. At this falloff the two nearest taps per axis suffice.
        int2 origin = int2(floor(f));
        [unroll] for(int j=0;j<2;j++) [unroll] for(int i=0;i<2;i++) {
            int2 pix = clamp(origin+int2(i,j),0,maxPix);
            float4 g = info.Load(int3(pix,0));
            float4 sampleCloud = cloud.Load(int3(pix,0));
            float2 filter = float2(origin+int2(i,j))-f;
            float k = exp2(-2.65*dot(filter,filter));
            resolveTap(z,g,sampleCloud,k,sum,weight,shade,shadeWeight);
        }
        sum /= max(weight,1e-6);
    } else {
        // Widen the existing footprint for noisy, thin wisps only.
        float lowBudget = orbit.z>=3 ? 1-smoothstep(48,80,style.y) : 0;
        [unroll] for(int j=-1;j<=1;j++) [unroll] for(int i=-1;i<=1;i++) {
            int2 pix = clamp(center+int2(i,j),0,maxPix);
            float4 g = info.Load(int3(pix,0));
            float2 filter = float2(i,j)-uv;
            float4 sampleCloud = cloud.Load(int3(pix,0));
            float radius = lerp(2.1,1.12,smoothstep(.2,.86,sampleCloud.a));
            radius *= 1+1.2*saturate(min(temporal.x,g.w)/6);
            radius = lerp(radius,1.4,lowBudget*(1-smoothstep(.08,.45,sampleCloud.a)));
            float k = exp2(-radius*dot(filter,filter));
            resolveTap(z,g,sampleCloud,k,sum,weight,shade,shadeWeight);
        }
        sum /= max(weight,1e-6);
    }
    shade /= max(shadeWeight,1e-6);
    if (weight<.0001 && z<layer.x*.7) { sum=0; shade=0; }
    // The foreground mask also cuts through flat terrain. Fade only the
    // resolved shadow from 128 to 512 m. Reciprocal depth spreads the
    // transition evenly across a projected plane without changing history.
    if (maskForeground()) shade *= 1-smoothstep(.25,1,foregroundDepth/z);
    return behindEffects(composite(sum,shade,z,r.uv),int2(r.pos.xy));
}

// Scatterer draws its additive flare before the cloud resolve. Attenuate
// its extinction texture first, independently of opaque vessel depth.
// The prior flight image traced through nearby vessels. Sample the solar
// disc in that image's own projection, without a GPU readback.
float4 Flare(Raster r) : SV_Target {
    float facing = dot(sun.xyz,look.xyz);
    if (facing<=0) return 0;
    float2 scale = float2(dot(dx.xyz,dx.xyz),dot(dy.xyz,dy.xyz));
    float2 center = float2(dot(sun.xyz,dx.xyz),dot(sun.xyz,dy.xyz))/(scale*facing) - jitter.xy;
    float2 uv = .5 + center*float2(.5,-.5);
    if (any(uv<0) || any(uv>1)) return 0;
    float2 edge = .5*options.x/target.xy;
    float2 disk = .00165*rsqrt(scale)/facing;
    float opacity = 0;
    [unroll] for(int i=-1;i<=1;i++) [unroll] for(int j=-1;j<=1;j++)
        opacity += cloud.SampleLevel(wrapLinear,clamp(uv+float2(i,j)*disk,edge,1-edge),0).a;
    return float4(0,0,0,saturate(opacity/9));
}
