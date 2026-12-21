// All distances are metres in a rotating, body-centred coordinate system.
cbuffer Frame : register(b0) {
    float4 eye, dx, dy, look, sun, layer, style, options, effects, target;
    float4 oldEye, oldDx, oldDy, oldLook, temporal, orbit, foregroundFX;
    float4 lightEast, lightNorth, lightUp, lightInfo; // tangent-radial lighting volume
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
    return normalize(look.xyz + (2*uv.x-1)*dx.xyz + (1-2*uv.y)*dy.xyz);
}

// Closest approach formulation remains usable in scaled space.
float2 crossings(float3 p, float3 d, float radius) {
    float along = -dot(p,d);
    float3 mid = p + d*along;
    float disc = radius*radius - dot(mid,mid);
    float halfChord = sqrt(max(0,disc));
    return disc > 0 ? along + float2(-halfChord,halfChord) : float2(1e10,-1e10);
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
// These axes are geographic directions expressed in the same moving
// coordinate frame as the ray. They apply only to global conditions.
cbuffer Geography : register(b2) {
    float4 longitudeZero, northPole, longitudeEast; // .w: replayMode, stormCount, 1/replayH
    float4 stormCore[8]; // xyz = geo unit center, w = peak wind (m/s)
    float4 stormAxis[8]; // xyz = shear tangent axis, w = eye radius (km)
};
Texture2D<float4> orbitalDetail : register(t10);
Texture2D<float4> layers0 : register(t12);
Texture2D<float4> state0 : register(t13);
Texture2D<float4> layers1 : register(t14);
Texture2D<float4> state1 : register(t15);
Texture2D<float4> replaySem : register(t18);  // R=closed, G=open, B=streets, A=convMid
Texture2D<float4> replayVert : register(t19); // R=lowBase/3km, G=lowTop/4.5km, B=conn, A=cirrus

bool isReplay() { return longitudeZero.w > .5; }

float3 geographic(float3 n) {
    return float3(dot(n,longitudeZero.xyz),dot(n,northPole.xyz),dot(n,longitudeEast.xyz));
}

float2 geoUV(float3 n) {
    float edge = .5/max(1,temporal.w);
    float lon = dot(n.xz,n.xz)<1e-12 ? 0 : atan2(n.z,n.x);
    return float2(.5+lon/6.28318530718,clamp(.5-asin(clamp(n.y,-1,1))/3.14159265,edge,1-edge));
}

// RGBA8 maps store layer fractions, sqrt(liquid), sqrt(ice), sqrt(energy)
// and two wind components. Decode the nonlinear channels before blending.
void earthSample(float3 n,float blend,out float4 layers,out float4 state) {
    float2 uv = geoUV(n);
    float4 a = layers0.SampleLevel(wrapLinear,uv,0);
    float4 b = layers1.SampleLevel(wrapLinear,uv,0);
    float4 c = state0.SampleLevel(wrapLinear,uv,0);
    float4 d = state1.SampleLevel(wrapLinear,uv,0);
    a.a *= a.a;
    b.a *= b.a;
    c.xy *= c.xy;
    d.xy *= d.xy;
    layers = lerp(a,b,blend);
    state = lerp(c,d,blend);
}

// Seamless sin-free 3D cellular Voronoi distance gap (d2 - d1) on the sphere.
float3 hash33(float3 p) {
    p = frac(p*float3(.1031,.1030,.0973));
    p += dot(p,p.yxz+33.33);
    return frac((p.xxy+p.yxx)*p.zyx);
}

// Fast 8-cell (2x2x2) seamless 3D cellular Voronoi distance gap (d2 - d1).
// Shifting base = floor(p - .5) surrounds p on all sides by the 8 nearest cells.
float worleyGap(float3 p) {
    float3 base = floor(p-.5), f = p-base;
    float d1 = 8, d2 = 8;
    [loop] for (int k=0; k<8; k++) {
        float3 g = float3(k&1, (k>>1)&1, (k>>2)&1);
        float3 r = g + .18 + .64*hash33(base+g) - f;
        float d = dot(r,r);
        if (d<d1) { d2=d1; d1=d; }
        else if (d<d2) { d2=d; }
    }
    return sqrt(d2)-sqrt(d1);
}

struct ReplayCloud {
    float3 cover;     // low, mid, high occupancy [0..1]
    float lowTop;     // normalized low top + cellular crown relief [0..1]
    float midTop;     // normalized mid top + tower relief [0..1]
    float lowTau;     // LWP-driven low optical depth
    float midTau;     // LWP/IWP-driven mid optical depth
    float iceAlpha;   // IWP-driven high cloud opacity
    float baseNorm;   // low cloud base normalized for flight
    float conn;       // vertical tower connectivity [0..1]
    float stable;     // stratiform stability [0..1]
};

// Typed global cloud synthesis from a compact static ERA5 replay snapshot (ASVR).
// Operates in seamless 3D geographic coordinates with zero poles/wrap seams.
ReplayCloud replayEval(float3 gn, float footprint) {
    ReplayCloud o = (ReplayCloud)0;
    float2 uv = geoUV(gn);
    float4 layers = layers0.SampleLevel(wrapLinear,uv,0);
    float4 st = state0.SampleLevel(wrapLinear,uv,0);
    float4 sem = replaySem.SampleLevel(wrapLinear,uv,0);
    float4 vert = replayVert.SampleLevel(wrapLinear,uv,0);
    float lwp = layers.a*layers.a;
    float iwp = st.r*st.r;
    float cape = st.g*st.g;
    float2 uvWind = (st.ba*255-128)*.25;

    // Local tangent basis on the geographic sphere (+X=0E, +Y=North, +Z=90E)
    float3 east = normalize(cross(gn,float3(0,1,0))+float3(0,0,1e-5));
    float3 north = cross(east,gn);
    float3 windVec = east*uvWind.x + north*uvWind.y;
    float windSpd = length(windVec);
    float3 windDir = windSpd>.5 ? windVec/windSpd : east;

    // Scale-aware detail attenuation so full-disc views stay alias-free
    float detail = 1-smoothstep(4500,15000,footprint);
    float cellFade = 1-smoothstep(2800,9500,footprint);

    // Earth-fixed 3D coordinates (km) with multi-scale organic domain warp
    float3 pKm = gn*6371.0;
    float3 warp = (noise3(gn*46.0).abr-.5)*28.0 + (noise3(gn.zxy*135.0).abr-.5)*7.5*detail;
    float3 pw = pKm + warp;

    // Mesoscale sub-0.5-deg semantic modulation (closed<->open pockets, cumulus<->streets)
    float mesoA = noise3(gn*54.0).a-.5;
    float mesoB = noise3(gn.yzx*96.0).b-.5;
    float w0 = sem.r, w1 = sem.g, w3 = sem.b;
    float w2 = saturate(1-w0-w1-w3);
    float shiftCO = .36*saturate(min(w0,w1)*4+.25*w0*smoothstep(.25,.75,vert.g))*tanh(2.4*mesoA+1.2*mesoB);
    w0 = max(.001,w0-shiftCO);
    w1 = max(.001,w1+shiftCO);
    float shiftCS = .26*saturate(min(w2,w3)*3.5+.2*w3)*tanh(2.2*mesoB);
    w2 = max(.001,w2+shiftCS);
    w3 = max(.001,w3-shiftCS);
    float wSum = w0+w1+w2+w3;
    w0/=wSum; w1/=wSum; w2/=wSum; w3/=wSum;

    // Shared multi-scale 3D billow hierarchy (no repeating 2D tiles)
    float broad = noise3(pw*(1.0/165.0)).a-.5;
    float envA = noise3(pw*(1.0/92.0)).r-.48;
    float envB = noise3(pw*(1.0/46.0)).g-.48;
    float fine = noise3(pw*(1.0/16.0)).b-.48;
    float envelope = 1.25*envA + .75*envB;

    // 1. Closed cells: polygonal domes with depressed seams (relief + LWP contrast)
    float closedZ = envelope*.75 + broad*.4;
    float crownClosed = .45*envA + .35*envB + .20*fine;
    [branch] if (w0>.03 && cellFade>.02 && layers.r>.03) {
        float g1 = worleyGap(pw*(1.0/25.0));
        float rim1 = exp(-pow(g1/.18,2));
        float subRim = smoothstep(.18, 0.0, abs(envB));
        float cellSig = .90*tanh(g1*2.9)-.40-.55*rim1-.18*subRim;
        closedZ = lerp(closedZ, .55*(1.05-2.45*rim1-.35*subRim+.35*broad)+.65*envelope, cellFade);
        crownClosed = lerp(crownClosed, cellSig+.30*broad+.18*fine, cellFade);
    }

    // 2. Open cells: 38 km convective wall rings around wide dark ocean holes
    float openZ = envelope*.9 + fine*.4;
    float crownOpen = envelope*.8;
    [branch] if (w1>.03 && cellFade>.02 && layers.r>.03) {
        float go = worleyGap(pw*(1.0/39.0)+float3(3.1,8.7,1.4));
        float wall = exp(-pow(go/.21,2));
        float turrets = .62+.52*tanh(2.4*(envB+.55*fine));
        openZ = lerp(openZ, 3.1*wall*turrets-1.50+.50*envelope, cellFade);
        crownOpen = lerp(crownOpen, 1.35*wall*turrets-.55+.30*fine, cellFade);
    }

    // 3. Scattered cumulus: grouped buoyant clusters with clear corridors
    float pockets = 1.45*envB + .85*fine + .55*broad;
    float cumulusZ = .55*pockets + 1.05*envelope;
    float crownCumulus = .90*max(0,cumulusZ+.25)-.22+.25*fine;

    // 4. Cloud streets: directional wind-aligned rolls
    float rolls = 0;
    [branch] if (w3>.04 && detail>.02 && layers.r>.03) {
        [unroll] for (int t=-2; t<=2; t++) {
            float3 pt = pw + windDir*(t*11.0);
            rolls += (noise3(pt*(1.0/24.0)).g-.48) + .65*(noise3(pt*(1.0/64.0)).r-.48);
        }
        rolls *= .28;
    }
    float streetsZ = 1.35*rolls + .45*pockets + .55*envelope;
    float crownStreets = .95*rolls + .35*envB + .20*fine;

    float zLow = w0*closedZ + w1*openZ + w2*cumulusZ + w3*streetsZ + .22*fine*detail;
    float crownLow = w0*crownClosed + w1*crownOpen + w2*crownCumulus + w3*crownStreets;

    // Coverage preserves ERA5 low fraction smoothly without flattening interiors
    float rLow = layers.r;
    float lowBias = (rLow-.5)*2.15;
    float lowAmp = .48*(1-.34*rLow*rLow) + .22*w1;
    float lowCov = smoothstep(.015,.12,rLow)*saturate(.5+lowBias+lowAmp*zLow);
    lowCov *= smoothstep(.02,.18,lowCov);

    // Mid layer: frontal sheet (1-sem.a) vs vertically coupled convective towers (sem.a + conn)
    float wConv = sem.a;
    float wFront = 1-wConv;
    float connBase = vert.b;
    float towerSrc = 1.35*envA + .85*envB + .40*fine;
    float midBand = 0;
    [branch] if (layers.g>.02) {
        float3 frontDir = normalize(cross(windDir,gn)+float3(1e-5,0,0));
        [unroll] for (int t=-1; t<=1; t++)
            midBand += noise3((pw+frontDir*(t*26.0))*(1.0/110.0)).b-.48;
        midBand *= .48;
    }
    float zMid = wFront*(.85*broad+.75*midBand+.45*envB) + wConv*(.95*towerSrc+.35*broad);
    float rMid = layers.g;
    float midCov = smoothstep(.015,.12,rMid)*saturate(.5+(rMid-.5)*2.2+.46*(1-.32*rMid*rMid)*zMid);
    midCov *= smoothstep(.02,.18,midCov);

    // High layer: fibrous sheared cirrus streaks (vert.a) vs broad anvil/ice veil (1-vert.a)
    float wCirrus = vert.a;
    float wVeil = 1-wCirrus;
    float streak = 0;
    [branch] if (layers.b>.02) {
        [unroll] for (int t=-2; t<=2; t++) {
            float3 pt = pw + windDir*(t*19.0);
            streak += (noise3(pt*(1.0/48.0)).a-.48) + .55*(noise3(pt*(1.0/130.0)).b-.48);
        }
        streak *= .26;
    }
    float zHigh = wCirrus*(1.25*streak+.45*envB) + wVeil*(.85*broad+.55*towerSrc+.35*streak);
    float rHigh = layers.b;
    float highCov = smoothstep(.015,.12,rHigh)*saturate(.5+(rHigh-.5)*2.1+.44*zHigh);
    highCov *= smoothstep(.02,.16,highCov);

    // Circulation-guided tropical cyclone override (eyes, eyewalls, spiral rainbands)
    int nStorms = (int)(northPole.w+.5);
    float stormBoostLwp = 0, stormBoostIwp = 0, stormEye = 0, stormWall = 0;
    [loop] for (int s=0; s<nStorms; s++) {
        float3 sc = stormCore[s].xyz;
        float3 d3 = gn-sc;
        float rKm = length(d3)*6371.0;
        [branch] if (rKm<440.0) {
            float peak = stormCore[s].w;
            float eyeR = max(10.0, stormAxis[s].w);
            float3 ax = stormAxis[s].xyz;
            float3 ay = cross(sc,ax);
            float lx = dot(d3,ax)*6371.0;
            float ly = dot(d3,ay)*6371.0;
            float hemi = sc.y>=0 ? 1.0 : -1.0;
            float ang = atan2(ly,lx)*hemi;
            float sDet = (noise3(pKm*(1.0/28.0)).g-.48) + .45*(noise3(pKm*(1.0/12.0)).b-.48);
            float phase = ang + (2.1+peak*.025)*log(1.0+rKm/42.0) + .22*sDet;
            float3 arc = float3(cos(phase)*rKm, sin(phase)*rKm, rKm*.35);
            float bandN = (noise3(arc*(1.0/115.0)).r-.48) + .55*(noise3(arc*(1.0/52.0)).g-.48);
            float envS = exp(-pow(rKm/(155.0+peak*2.4),2));
            float band = saturate(.46+.65*bandN+.15*cos(ang)+.28*saturate(lwp*2+iwp)+.18*sDet);
            float rho = rKm/eyeR + .12*sDet;
            float eye = saturate((1.24-rho)*1.7)*smoothstep(22.0,34.0,peak);
            float wall = exp(-pow((rho-1.62)/.58,2))*smoothstep(18.0,30.0,peak);
            float core = exp(-pow(rKm/95.0,2));
            float fillL = max(wall, band*envS*.82);
            float fillH = max(wall, band*envS*.58);
            float gap = pow(1-band,2)*envS*(1-core)*(1-.45*saturate(lwp*2+iwp));
            lowCov = saturate((lowCov+(1-lowCov)*fillL)*(1-eye*.97)*(1-gap*.28));
            midCov = saturate((midCov+(1-midCov)*fillL)*(1-eye*.97)*(1-gap*.28));
            highCov = saturate((highCov+(1-highCov)*fillH)*(1-eye*.97)*(1-gap*.44));
            stormBoostLwp = max(stormBoostLwp, .35*wall+.16*band*envS);
            stormBoostIwp = max(stormBoostIwp, .52*wall+.24*band*envS);
            stormWall = max(stormWall, wall);
            stormEye = max(stormEye, eye);
        }
    }

    // Concentrate in-cloud LWP/IWP inside occupied pixels & modulate by cellular crowns/cores!
    // This fixes the flat-white-slab defect on dense stratocumulus decks AND restores cumulus tonal range.
    float occLM = max(lowCov, .75*midCov);
    float inCloudScale = 1.0/max(.22, max(rLow, .7*rMid));
    float lwpMod = exp(.88*clamp(crownLow+.22*broad, -1.1, 1.1));
    float lwpLocal = saturate((lwp*inCloudScale*lwpMod + stormBoostLwp)*pow(occLM, 1.15)*(1-stormEye*.95));
    float iwpMod = exp(.78*clamp(zHigh, -1.1, 1.1));
    float iwpLocal = saturate((iwp/max(.25,rHigh)*iwpMod + stormBoostIwp)*pow(highCov, 1.15)*(1-stormEye*.96));

    // Optical thickness from physical LWP/IWP + thickness
    float thick0 = max(.2, vert.g*4.5 - vert.r*3.0);
    o.cover = float3(lowCov, midCov, highCov);
    o.lowTau = lowCov*(160.0*lwpLocal + 2.4*clamp(thick0,.2,2.0)*pow(lowCov,1.3));
    o.midTau = midCov*(115.0*lwpLocal*.55 + 22.0*iwpLocal + 2.6*pow(midCov,1.2));
    o.iceAlpha = saturate(highCov*(1-exp(-(46.0*iwpLocal + .65*highCov))));
    o.lowTop = saturate(vert.g*.78 + .32*crownLow*saturate(lowCov*2.5) + .25*stormWall);
    o.midTop = saturate(.45 + .30*zMid + .35*connBase*saturate(towerSrc+.5) + .35*stormWall);
    o.baseNorm = saturate(vert.r*1.15);
    o.conn = saturate(connBase*(.5+.8*saturate(towerSrc+.5)) + stormWall);
    o.stable = saturate(w0*(1-cape*2) + .45*wFront*(1-wConv));
    return o;
}

// Fast high-cloud ice/cirrus evaluator (no Worley) so Orbit() only invokes replayEval once.
float replayIce(float3 gn) {
    float2 uv = geoUV(gn);
    float4 layers = layers0.SampleLevel(wrapLinear,uv,0);
    float4 st = state0.SampleLevel(wrapLinear,uv,0);
    float4 vert = replayVert.SampleLevel(wrapLinear,uv,0);
    float iwp = st.r*st.r;
    float2 uvWind = (st.ba*255-128)*.25;
    float3 east = normalize(cross(gn,float3(0,1,0))+float3(0,0,1e-5));
    float3 north = cross(east,gn);
    float3 windVec = east*uvWind.x + north*uvWind.y;
    float windSpd = length(windVec);
    float3 windDir = windSpd>.5 ? windVec/windSpd : east;
    float3 pKm = gn*6371.0;
    float3 pw = pKm + (noise3(gn*46.0).abr-.5)*24.0;
    float broad = noise3(pw*(1.0/165.0)).a-.5;
    float envB = noise3(pw*(1.0/46.0)).g-.48;
    float streak = 0;
    [branch] if (layers.b>.02) {
        [unroll] for (int t=-2; t<=2; t++) {
            float3 pt = pw + windDir*(t*19.0);
            streak += (noise3(pt*(1.0/48.0)).a-.48) + .55*(noise3(pt*(1.0/130.0)).b-.48);
        }
        streak *= .26;
    }
    float zHigh = vert.a*(1.25*streak+.45*envB) + (1-vert.a)*(.95*broad+.45*streak);
    float rHigh = layers.b;
    float highCov = smoothstep(.015,.12,rHigh)*saturate(.5+(rHigh-.5)*2.1+.44*zHigh);
    highCov *= smoothstep(.02,.16,highCov);
    float stormBoost = 0, stormEye = 0;
    int nStorms = (int)(northPole.w+.5);
    [loop] for (int s=0; s<nStorms; s++) {
        float3 sc = stormCore[s].xyz;
        float3 d3 = gn-sc;
        float rKm = length(d3)*6371.0;
        [branch] if (rKm<420.0) {
            float peak = stormCore[s].w;
            float eyeR = max(10.0, stormAxis[s].w);
            float3 ax = stormAxis[s].xyz;
            float3 ay = cross(sc,ax);
            float ang = atan2(dot(d3,ay)*6371.0, dot(d3,ax)*6371.0)*(sc.y>=0 ? 1.0 : -1.0);
            float sDet = noise3(pKm*(1.0/28.0)).g-.48;
            float phase = ang + (2.1+peak*.025)*log(1.0+rKm/42.0) + .22*sDet;
            float3 arc = float3(cos(phase)*rKm, sin(phase)*rKm, rKm*.35);
            float bandN = (noise3(arc*(1.0/115.0)).r-.48) + .55*(noise3(arc*(1.0/52.0)).g-.48);
            float envS = exp(-pow(rKm/(155.0+peak*2.4),2));
            float band = saturate(.46+.65*bandN+.15*cos(ang)+.28*saturate(iwp*2)+.18*sDet);
            float rho = rKm/eyeR + .12*sDet;
            float eye = saturate((1.24-rho)*1.7)*smoothstep(22.0,34.0,peak);
            float wall = exp(-pow((rho-1.62)/.58,2))*smoothstep(18.0,30.0,peak);
            float core = exp(-pow(rKm/95.0,2));
            float gap = pow(1-band,2)*envS*(1-core);
            highCov = saturate((highCov+(1-highCov)*max(wall,band*envS*.58))*(1-eye*.97)*(1-gap*.44));
            stormBoost = max(stormBoost, .52*wall+.24*band*envS);
            stormEye = max(stormEye, eye);
        }
    }
    float iwpLocal = saturate((iwp/max(.25,rHigh)*exp(.75*clamp(zHigh,-1.1,1.1))+stormBoost)*pow(highCov,1.15)*(1-stormEye*.96));
    return saturate(highCov*(1-exp(-(46.0*iwpLocal+.65*highCov))));
}

// Loop-free, hardware-trilinear typed cloud synthesis at any orbital scale using
// billow.raw's pre-baked 3D Worley cellular bubbles (.g) & multi-scale billows (.r/.b/.a).
// Eliminates 8 km hemisphere-atlas pixelation at close orbit (245-520 km) while staying < 1 ms.
ReplayCloud replayFast(float3 gn, float footprint) {
    ReplayCloud o = (ReplayCloud)0;
    float2 uv = geoUV(gn);
    float4 layers = layers0.SampleLevel(wrapLinear,uv,0);
    float4 st = state0.SampleLevel(wrapLinear,uv,0);
    float4 sem = replaySem.SampleLevel(wrapLinear,uv,0);
    float4 vert = replayVert.SampleLevel(wrapLinear,uv,0);
    float lwp = layers.a*layers.a;
    float iwp = st.r*st.r;
    float cape = st.g*st.g;
    float2 uvWind = (st.ba*255-128)*.25;

    float3 east = normalize(cross(gn,float3(0,1,0))+float3(0,0,1e-5));
    float3 north = cross(east,gn);
    float3 windVec = east*uvWind.x + north*uvWind.y;
    float windSpd = length(windVec);
    float3 windDir = windSpd>.5 ? windVec/windSpd : east;

    float detail = 1-smoothstep(3500,14000,footprint);
    float fineFade = 1-smoothstep(1200,5500,footprint);

    // Earth-fixed 3D coordinates (km) + oblique reflection to prevent any axis repetition
    float3 pKm = gn*6371.0;
    float3 bend = (noise3(gn*42.0).abr-.5)*32.0 + (noise3(gn.zxy*115.0).abr-.5)*9.0*detail;
    float3 pw = pKm + bend;

    // Sub-0.5-deg mesoscale semantic modulation (closed<->open pockets, cumulus<->streets)
    float mesoA = noise3(gn*52.0).a-.5;
    float mesoB = noise3(gn.yzx*94.0).b-.5;
    float w0 = sem.r, w1 = sem.g, w3 = sem.b;
    float w2 = saturate(1-w0-w1-w3);
    float shiftCO = .36*saturate(min(w0,w1)*4+.25*w0*smoothstep(.25,.75,vert.g))*tanh(2.4*mesoA+1.2*mesoB);
    w0 = max(.001,w0-shiftCO); w1 = max(.001,w1+shiftCO);
    float shiftCS = .26*saturate(min(w2,w3)*3.5+.2*w3)*tanh(2.2*mesoB);
    w2 = max(.001,w2+shiftCS); w3 = max(.001,w3-shiftCS);
    float wSum = w0+w1+w2+w3;
    w0/=wSum; w1/=wSum; w2/=wSum; w3/=wSum;

    // Multi-scale pre-baked 3D Worley bubbles (.g = 8/16/32-cell 3D Voronoi domes!) & billows (.r/.b/.a)
    // 185 km tile / 8 cells = 23 km closed cells; 280 km tile / 8 cells = 35 km open cells!
    float4 nBroad = noise3(pw*(1.0/260.0));
    float4 nClosed = noise3(pw*(1.0/185.0) + float3(.17,.43,.29));
    float4 nOpen = noise3(pw.zxy*(1.0/285.0) + float3(.61,.13,.77));
    float4 nMed = noise3(pw.yzx*(1.0/95.0) + .06*(nBroad.abr-.5));
    float4 nFine = noise3(pw*(1.0/36.0) + .05*(nMed.abr-.5));

    float broad = (nBroad.b-.5)*1.8;
    float env = (nBroad.r-.48)*1.55 + (nMed.r-.48)*1.05;
    float fine = (nFine.g-.52)*1.3*fineFade;

    // 1. Closed cells: smooth 3D Worley domes (.g high in center, sharp depressed seam when .g is low)
    float dome = smoothstep(.24, .82, nClosed.g);
    float seam = 1.0 - smoothstep(.20, .44, nClosed.g);
    float closedZ = .62*(.95 - 2.35*seam + .35*broad) + .68*env;
    float crownClosed = (dome-.48)*1.45 - .42*seam + .32*broad + .22*fine;

    // 2. Open cells: raised convective wall rings around clear ocean cell centers!
    float ring = smoothstep(.42, .18, nOpen.g); // bright along 35 km cell boundaries, 0 in cell centers
    float turrets = .55 + .55*smoothstep(.25, .82, nMed.g + .25*fine);
    float openZ = 2.65*ring*turrets - 1.32 + .48*env;
    float crownOpen = 1.35*ring*turrets - .52 + .35*fine;

    // 3. Scattered cumulus: grouped buoyant billow clusters with crisp clear corridors
    float cumulusZ = .65*(nMed.g-.48)*2.1 + 1.10*env + .38*fine;
    float crownCumulus = .95*max(0, cumulusZ+.22) - .20 + .30*fine;

    // 4. Cloud streets: 3-tap directional rolls along actual ERA5 surface wind
    float s0 = noise3((pw - windDir*18.0)*(1.0/88.0)).g;
    float s1 = noise3(pw*(1.0/88.0)).g;
    float s2 = noise3((pw + windDir*18.0)*(1.0/88.0)).g;
    float rolls = ((s0+s1+s2)/3.0 - .50)*2.6;
    float streetsZ = 1.25*rolls + .52*env + .30*fine;
    float crownStreets = .95*rolls + .30*fine;

    float zLow = w0*closedZ + w1*openZ + w2*cumulusZ + w3*streetsZ + .18*fine;
    float crownLow = w0*crownClosed + w1*crownOpen + w2*crownCumulus + w3*crownStreets;

    float rLow = layers.r;
    float lowBias = (rLow-.5)*2.15;
    float lowAmp = .46*(1-.34*rLow*rLow) + .24*w1;
    float lowCov = smoothstep(.015,.12,rLow)*saturate(.5+lowBias+lowAmp*zLow);
    lowCov *= smoothstep(.02,.18,lowCov);

    // Mid deck: frontal sheet vs convective towers
    float wConv = sem.a, wFront = 1-wConv;
    float3 frontDir = normalize(cross(windDir,gn)+float3(1e-5,0,0));
    float mBand = ((noise3((pw-frontDir*28.0)*(1.0/160.0)).r + noise3((pw+frontDir*28.0)*(1.0/160.0)).r)*.5 - .48)*2.2;
    float towerSrc = env + .55*(nMed.g-.48)*2.0;
    float zMid = wFront*(.85*broad + .80*mBand + .35*fine) + wConv*(.95*towerSrc + .35*broad);
    float rMid = layers.g;
    float midCov = smoothstep(.015,.12,rMid)*saturate(.5+(rMid-.5)*2.2+.46*(1-.32*rMid*rMid)*zMid);
    midCov *= smoothstep(.02,.18,midCov);

    // High deck: sheared fibrous cirrus streaks vs anvil ice veil
    float wCirrus = vert.a, wVeil = 1-wCirrus;
    float c0 = noise3((pw - windDir*26.0)*(1.0/115.0)).a;
    float c1 = noise3(pw*(1.0/115.0)).a;
    float c2 = noise3((pw + windDir*26.0)*(1.0/115.0)).a;
    float streak = ((c0+c1+c2)/3.0 - .50)*2.5;
    float zHigh = wCirrus*(1.25*streak + .40*fine) + wVeil*(.85*broad + .55*towerSrc + .35*streak);
    float rHigh = layers.b;
    float highCov = smoothstep(.015,.12,rHigh)*saturate(.5+(rHigh-.5)*2.1+.44*zHigh);
    highCov *= smoothstep(.02,.16,highCov);

    // Smooth analytic tropical cyclone eyes, eyewalls & spiral rainbands (loop-free top-3 storms!)
    float stormBoostLwp = 0, stormBoostIwp = 0, stormEye = 0, stormWall = 0;
    [unroll] for (int s=0; s<3; s++) {
        if ((float)s + .5 < northPole.w) {
            float3 sc = stormCore[s].xyz;
            float3 d3 = gn-sc;
            float rKm = length(d3)*6371.0;
            if (rKm < 440.0) {
                float peak = stormCore[s].w;
                float eyeR = max(10.0, stormAxis[s].w);
                float3 ax = stormAxis[s].xyz;
                float3 ay = cross(sc,ax);
                float ang = atan2(dot(d3,ay)*6371.0, dot(d3,ax)*6371.0)*(sc.y>=0 ? 1.0 : -1.0);
                float sDet = (nMed.a-.5)*1.2 + (nFine.b-.5)*.65*fineFade;
                float phase = ang + (2.1+peak*.025)*log(1.0+rKm/42.0) + .24*sDet;
                float3 arc = float3(cos(phase)*rKm, sin(phase)*rKm, rKm*.35);
                float bandN = (noise3(arc*(1.0/140.0)).r-.48)*1.8 + (noise3(arc*(1.0/60.0)).g-.48)*1.1;
                float envS = exp(-pow(rKm/(155.0+peak*2.4),2));
                float band = saturate(.46+.45*bandN+.14*cos(ang)+.28*saturate(lwp*2+iwp)+.16*sDet);
                float rho = rKm/eyeR + .09*sDet;
                float eye = saturate((1.24-rho)*1.85)*smoothstep(22.0,34.0,peak);
                float wall = exp(-pow((rho-1.62)/.58,2))*smoothstep(18.0,30.0,peak);
                float core = exp(-pow(rKm/95.0,2));
                float fillL = max(wall, band*envS*.82);
                float fillH = max(wall, band*envS*.58);
                float gap = pow(1-band,2)*envS*(1-core)*(1-.45*saturate(lwp*2+iwp));
                lowCov = saturate((lowCov+(1-lowCov)*fillL)*(1-eye*.97)*(1-gap*.28));
                midCov = saturate((midCov+(1-midCov)*fillL)*(1-eye*.97)*(1-gap*.28));
                highCov = saturate((highCov+(1-highCov)*fillH)*(1-eye*.97)*(1-gap*.44));
                stormBoostLwp = max(stormBoostLwp, .35*wall+.16*band*envS);
                stormBoostIwp = max(stormBoostIwp, .52*wall+.24*band*envS);
                stormWall = max(stormWall, wall);
                stormEye = max(stormEye, eye);
            }
        }
    }

    float occLM = max(lowCov, .75*midCov);
    float inCloudScale = 1.0/max(.22, max(rLow, .7*rMid));
    float lwpMod = exp(.85*clamp(crownLow+.22*broad, -1.1, 1.1));
    float lwpLocal = saturate((lwp*inCloudScale*lwpMod + stormBoostLwp)*pow(occLM, 1.15)*(1-stormEye*.95));
    float iwpMod = exp(.75*clamp(zHigh, -1.1, 1.1));
    float iwpLocal = saturate((iwp/max(.25,rHigh)*iwpMod + stormBoostIwp)*pow(highCov, 1.15)*(1-stormEye*.96));

    float thick0 = max(.2, vert.g*4.5 - vert.r*3.0);
    o.cover = float3(lowCov, midCov, highCov);
    o.lowTau = lowCov*(165.0*lwpLocal + 2.4*clamp(thick0,.2,2.0)*pow(lowCov,1.3));
    o.midTau = midCov*(115.0*lwpLocal*.55 + 22.0*iwpLocal + 2.6*pow(midCov,1.2));
    o.iceAlpha = saturate(highCov*(1-exp(-(46.0*iwpLocal + .65*highCov))));
    o.lowTop = saturate(vert.g*.76 + .34*crownLow*saturate(lowCov*2.5) + .26*stormWall);
    o.midTop = saturate(.46 + .28*zMid + .35*vert.b*saturate(towerSrc+.5) + .35*stormWall);
    o.baseNorm = saturate(vert.r*1.15);
    o.conn = saturate(vert.b*(.5+.8*saturate(towerSrc+.5)) + stormWall);
    o.stable = saturate(w0*(1-cape*2) + .45*wFront*(1-wConv));
    return o;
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
    return .61*(noise3(n.zxy*(eye.w/217000)).abr-.5);
}

float4 earthWeather(float3 n) {
    // 100% branchless so unrolled 15-probe LightSlice/March shadow loops compile instantaneously.
    float3 gn = geographic(n);
    float2 uv = geoUV(gn);
    float4 layers,state;
    earthSample(gn,orbit.y,layers,state);
    float rep = saturate(longitudeZero.w);
    float4 sem = replaySem.SampleLevel(wrapLinear,uv,0);
    float4 vert = replayVert.SampleLevel(wrapLinear,uv,0);
    float3 q = lerp(n*(eye.w/83000), gn*(6371.0/82.0), rep);
    float4 field0 = noise3(q);
    float bank = field0.a-.5;
    float pockets = noise3(q.zxy*2.31+.14*(field0.abr-.5)).b-.5;

    // Legacy procedural Earth path (exact original formula when rep == 0)
    float lift = smoothstep(.015,.24,state.y)*smoothstep(.008,.16,layers.a+state.x);
    float stable0 = smoothstep(.30,.91,layers.r+.27*layers.g)*(1-.87*lift);
    float low0 = layers.r;
    float supply0 = low0+low0*(1-low0)*(1.75*bank+.68*pockets);
    float cover0 = smoothstep(.012,.16,low0)*saturate(.13+.62*supply0+.18*stable0);
    float base0 = .07-.14*stable0+.056*bank-.06*lift+.064*stable0*pockets;
    float upper0 = .44+.38*layers.g+.05*bank;
    float4 legacyOut = float4(cover0,stable0,base0,upper0);

    // Typed ERA5 replay flight path (active when rep == 1; zero branches)
    float w0 = sem.r, w1 = sem.g, w3 = sem.b, w2 = saturate(1-w0-w1-w3);
    float mod = w0*(.65*bank+.35*pockets) + w1*(1.65*pockets+.75*bank) + (w2+w3)*(1.15*bank+.85*pockets);
    float hasStorm = step(.5, northPole.w);
    float rho0 = length(gn-stormCore[0].xyz)*6371.0/max(10.0, stormAxis[0].w);
    float sEye = hasStorm*saturate((1.24-rho0)*1.7)*smoothstep(22.0,34.0,stormCore[0].w);
    float sWall = hasStorm*exp(-pow((rho0-1.65)/.62,2))*smoothstep(18.0,30.0,stormCore[0].w);
    float lowR = saturate((layers.r+(1-layers.r)*sWall)*(1-sEye*.96));
    float midR = saturate((layers.g+(1-layers.g)*sWall)*(1-sEye*.96));
    float supplyR = lowR + lowR*(1-lowR)*1.65*mod;
    float stableR = saturate(w0*(1-state.y*2)+.40*(1-sem.a));
    float coverR = smoothstep(.015,.14,lowR)*saturate(.12+.64*supplyR+.18*stableR);
    float baseR = lerp(-.14,.16,saturate(vert.r*1.15)) - .06*saturate(vert.b+sWall) + .04*bank;
    float upperR = saturate(.40+.42*midR+.26*saturate(vert.b+sWall));
    float4 replayOut = float4(coverR,stableR,baseR,upperR);

    return lerp(legacyOut, replayOut, rep);
}
#endif

float4 weather(float3 p) {
    float3 n = normalize(p);
#ifdef ASVC_EARTH
    [branch] if (temporal.w>0) return earthWeather(n);
#endif
    return weatherAt(n,fronts(n),style.z);
}

// Storm potential and growth phase are fixed at the cell centre.
// Cache the last visited cell along the ray, including empty tiles.
struct Cell {
    float3 tile;
    float energy;
    float pulse;
    float base;
};

Cell emptyCell() {
    Cell cell = (Cell)0;
    cell.tile = 1e8;
    return cell;
}

// Intersect a jittered 3D lattice with the sphere. The entire cell, including
// its downwind anvil, fits within its tile, so no neighbour search is needed.
float convection(float3 p, float h, bool fine, inout Cell cell, float cone) {
    if (options.w<=layer.y || abs(p.y)>.99*length(p)) return 0;
    float3 up = normalize(p);
    float tiles = eye.w/(19500*style.x);
    float3 pos = up*tiles;
    float3 origin = float3(.39,.62,.12);
    float3 tile = floor(pos+origin);
    float4 seed = noise3(tile*.371+.163);
    float3 centre = tile+.5-origin+(seed.rga-.5)*.24;
    float3 delta = pos-centre;
    float d2 = dot(delta,delta);
    if (d2>=.14) return 0;
    [branch] if (any(tile!=cell.tile)) {
        cell.tile = tile;
        cell.energy = 0;
        // Evaluate at the cell centre to avoid splitting the cap on
        // glancing cuts or displacing it as the camera moves.
        float offset = abs(length(centre)-tiles);
        if (offset<.205) {
            float4 localWeather = weather(centre);
            cell.base = localWeather.z;
            float potential = smoothstep(.36,.69,localWeather.x)*(1-.96*localWeather.y)*
                (1-smoothstep(.68,.96,abs(normalize(centre).y)))*(1-smoothstep(.115,.205,offset));
            cell.pulse = .5+.5*sin(6*style.z + 18*seed.a);
            cell.energy = saturate(potential*(.42+.8*cell.pulse)+.45*(seed.b-.5)*smoothstep(.05,.30,potential));
        }
    }
    float energy = cell.energy;
    if (energy<.10) return 0;
    delta -= up*dot(delta,up);
    float pulse = cell.pulse;
    float mature = smoothstep(.56,.823,energy);
    float storm = (options.w-layer.x)/(layer.y-layer.x);
    h -= cell.base;
    float height = min(storm-cell.base,lerp(.38,storm-cell.base,smoothstep(.10,.92,energy)));
    if (height<=0) return 0;
    float z = h/height;
    if (z<=0 || z>=1) return 0;
    // Updrafts gather into turrets around a rising core. Above the
    // inversion, outflow spreads in a shallower downwind sheet.
    float3 wind = cross(float3(0,1,0),up);
    float3 uv = p/(16900*style.x)-up*.032*sin(6*style.z);
    float4 shape = noise3(uv);
    float4 detail = noise3(uv*3.61+.038*shape.abr);
    float folds = (detail.g-.5)*.063+(detail.r-.5)*.032;
    if (fine) {
        float4 tuft = noise3(uv*11.8+.036*detail.abr);
        // Small lobes gather on protruding, actively rising folds.
        float relief = smoothstep(.22,.72,detail.g+.21*(shape.a-.5));
        folds += (tuft.g-.5)*lerp(.016,.035,relief)+(tuft.r-.5)*.008;
        float4 bead = noise3(uv*38+.045*tuft.abr);
        folds += (bead.g-.5)*lerp(.003,.008,relief);
    }
    float edge = (shape.r-.5)*.094+(shape.g-.5)*.068+folds;
    // A mature column loses its smaller protrusions as it feeds
    // the ice outflow. Young towers keep their rounded growing tips.
    float column = mature*smoothstep(.15,.66,z);
    edge = lerp(edge, (shape.a-.5)*.046+(shape.r-.5)*.05+folds*.32,column);
    float rise = smoothstep(.08,.9,z);
    float3 axis = delta-wind*.022*rise;
    float r = length(axis);
    float width = .071+.040*energy+.081*(1-smoothstep(.14,.60,z));
    width += column*(.091*smoothstep(.47,.82,z)-.027);
    float dome = .145*smoothstep(.69+.14*mature,1,z);
    float core = width-r+edge-dome;
    float4 buds = noise3((up*tiles+.14*axis)*.93+shape.bra*.037);
    float capHeight = .31+.48*smoothstep(.27,.73,buds.r)+edge-.124*mature;
    float budsWidth = .162+.03*energy-.091*rise;
    float turrets = min(budsWidth-r+edge,(capHeight-z)*.37+folds);
    // Multiple updrafts can break through the flanks. Their tops are
    // rounded independently, well below the more diffuse ice outflow.
    float3 east = normalize(wind);
    float3 north = cross(up,east);
    float sa,ca;
    sincos(13*seed.g,sa,ca);
    float2 local = float2(dot(axis,east),dot(axis,north));
    float2 side = float2(ca,sa);
    [unroll] for (int k=0;k<3;k++) {
        float vigor = seed[k];
        float summit = (.385+.32*vigor+.084*pulse)*(1-.32*mature);
        float girth = (.056+.041*seed[k+1])*(1-.09*mature);
        float2 lateral = local-side*(.107+.090*vigor+.016*rise)*(1-.34*mature);
        float3 cap = float3(lateral,max(z-summit+.17,0)*girth/.17);
        // Keep strong billows attached to the feeder column. The
        // large-scale displacement falls off before it can turn a
        // narrow turret into a stack of disconnected droplets.
        float skin = (edge*.49+folds*.19)*(1-.38*mature);
        turrets = max(turrets,girth-length(cap)+skin);
        side = float2(-.5*side.x-.866*side.y,.866*side.x-.5*side.y);
    }
    float crisp = smoothstep(.12,.70,pulse*.36+energy*.64)*smoothstep(.02,.31,z);
    crisp *= 1-.45*column;
    float tower = smoothstep(lerp(-.024,.009,crisp),lerp(.069,.017,crisp),max(core,turrets));
    // A broad skylight probe covers both sides of a narrow boundary.
    if (cone>0) tower = smoothstep(.012-cone,.012+cone,max(core,turrets));
    // Keep incipient storms rounded. The cap broadens and shears as
    // the cell matures, and different cells reach different widths.
    float spread = mature*lerp(.71,1,smoothstep(.18,.81,seed.r));
    float3 fan = delta-wind*(.054+.071*spread);
    fan += north*(shape.b-.5)*.064;
    float outflow = length(fan-.37*wind*dot(fan,wind));
    float rim = outflow/(.126+.159*spread);
    // The spreading ice has a common upper boundary. Stretch the
    // fine structure downwind and put most relief on the underside.
    float downwind = smoothstep(-.14,.18,dot(fan,wind));
    float3 streak = fan-.64*wind*dot(fan,wind);
    float4 ice = noise3(streak*2.3 + seed.bra + up*z*.74);
    // Fray the outflow along the wind. Thin wisps modulate opacity
    // much more than the height of the anvil top.
    float fiber = (detail.a-.5)*.45 + (shape.g-.48)*.16;
    if (fine && z>.53) {
        float4 strands = noise3(streak*10.3+seed.bra+up*z*2.9+ice.abr*.32);
        fiber += smoothstep(.53,.68,z)*(strands.r-.5+.31*(strands.g-.48));
    }
    float feather = ice.r-.5+.38*(ice.g-.48)+.37*fiber;
    float fringe = rim-.41*(buds.a-.5)-.44*feather-.23*(shape.b-.5);
    // Near the updraft a compact dome can overshoot the ice plane.
    // Disturb the outer margin much more than the altitude of the lid.
    float domeLift = (1-smoothstep(.01,.105,r))*.025*pulse;
    float lid = .892+.021*(shape.b-.5)+.028*feather+.020*fiber-.006*rim*rim+domeLift;
    float base = .723+.136*smoothstep(.06,.85,rim)+.075*(shape.a-.5)+.052*feather+.051*fiber;
    float fringeWidth = .044+.106*downwind;
    float edgeIce = 1-smoothstep(.76-fringeWidth,1+fringeWidth,fringe);
    float fade = .011+.013*downwind+.012*smoothstep(.44,1,fringe);
    float slab = smoothstep(base-2*fade,base+fade,z)*(1-smoothstep(lid-fade,lid+.66*fade,z));
    float anvil = edgeIce*slab*lerp(1.15,.265,downwind)*saturate(.74+.81*feather+.56*fiber);
    tower *= (1-mature*smoothstep(.81,.86,z))*(1-.25*column);
    float taper = smoothstep(.015,.12,h)*(1-smoothstep(.96,1,z));
    return max(tower*(1+4.65*crisp*crisp),anvil*mature)*taper*
        smoothstep(.10,.38,energy)*(1-smoothstep(.09,.14,d2));
}

float sampleDensity(float3 p, float h, float4 w, bool fine, inout Cell cell, float cone) {
    if (h>=shellHeight()) return 0;
    float tower = convection(p,h,fine,cell,cone);
    float3 q = p / (16900*style.x);
#ifdef ASVC_EARTH
    if (temporal.w>0) q += earthOffset(normalize(p));
#endif
    if (w.w>.54 && h>.65) {
        float4 mid = noise3(q*.64 + float3(.17,.36,.04)+ .06*sin(style.z));
        float level = 1.09+.29*(mid.b-.5)-.12*w.y;
        float thickness = .055+.14*smoothstep(.54,.81,w.w);
        float depth = abs(h-level)/thickness;
        float wet = mid.r+.34*(mid.g-.48)+1.6*(w.w-.65)-.48;
        if (fine && depth<1) {
            float4 ripples = noise3(q.zxy*3.2+mid.bra*.13);
            wet += (ripples.g-.48)*.14+(ripples.r-.5)*.085;
        }
        tower = max(tower,.66*smoothstep(.54,.7,w.w)*smoothstep(0,.2,wet-.2*depth*depth)
                    *(1-smoothstep(.55,1,depth))*smoothstep(.65,.79,h));
    }
    h -= w.z;
    // Outside these hard base/crown bounds taper is identically zero.
    if (h<=.005 || h>=1.16 || w.x<.035) return tower;
    // Pull some of a cumulus crown down into its supporting stem.
    float stem = (1-w.y)*smoothstep(.23,.63,w.x);
    float3 up = normalize(p);
    float3 main = q + up*(stem*.014*(1-smoothstep(.13,.53,h))-h*w.x*.084);
    float3 flow = float3(sin(style.z*5),cos(style.z*5),sin(style.z*3));
    q += flow*.031;
    float4 n = noise3(main+.019*flow);
    // Broad, slowly varying air masses organize neighboring lobes.
    // Mix two fixed scales so changing humidity cannot slide the noise
    // coordinates or change their phase over a planet-sized distance.
    float4 group = noise3((main+.019*flow)*.41);
    float organized = smoothstep(.23,.78,.47*group.b+.22*w.y+.43*w.x);
    float bankSize = .19+.65*organized;
    n.rg = lerp(n.rg,group.rg,bankSize);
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
    float quiet = organized*smoothstep(.53,.89,w.x);
    // Stable caps suppress buoyancy. Vary the depth between
    // neighboring parcels to avoid clipping adjacent crowns together.
    crown *= (1-.17*quiet)*clamp(1+.62*(group.a-.5)+.39*(n.r-.48),.58,1.35);
    crown = min(crown,min(1.16,1.44-w.z));
    // The condensation level rises in dry pockets and varies less
    // beneath stable sheets. Keep the lowest bases inside the profile.
    float dry = smoothstep(.19,.78,.51*n.a+.32*(1-n.g)+.17*(1-w.x));
    float bottom = (.012+.156*dry)*lerp(1,.52,w.y);
    // Break up the parallel condensation and sheet boundaries. Keep
    // this displacement identical for view, sunlight and shadow rays.
    float4 baseNoise = noise3(q.zxy*3.83 + group.abr*.14);
    bottom = max(.005,bottom + .066*(baseNoise.g-.5)+.034*(baseNoise.r-.5));
#ifdef ASVC_EARTH
    if (temporal.w>0) {
        // Let dry stratus margins converge towards the middle of the
        // deck. Both the density and shadow paths use these boundaries.
        float stable = smoothstep(.36,.87,w.y);
        float margin = 1-smoothstep(.29,.84,w.x+.37*(group.b-.5)+.29*(n.r-.48));
        float span = max(0,crown-bottom);
        bottom += span*.18*stable*margin;
        crown -= span*.57*stable*margin;
    }
#endif
    if (h<=bottom || h>=crown || crown<=bottom+.025) return tower;
    float taper = smoothstep(bottom,bottom+.083,h)*(1-smoothstep(crown*lerp(.33,.68,w.y),crown,h));
    float mass = n.r + .36*(n.g-.48) + .66*(w.x-.5) - .506;
    mass += .083*organized*(group.a-.5)+.028*quiet;
    mass += w.y*(.14+.18*(.5-n.r))*smoothstep(.16,.55,w.x);
    mass -= (.11*dry+.034-.034*stem)*(1-smoothstep(.17,.63,h));
    // A shallow, connected bank shares the base of the growing
    // cumulus. Its broad humidity variations keep clear sectors open.
    float moisture = w.x+.13*w.y+.33*(n.b-.5);
    float deck = smoothstep(.63,.86,moisture);
    float body = n.r+.17*(n.g-.5)+.33*(n.b-.5);
    float depth = .104+.204*deck+.12*(body-.5);
#ifdef ASVC_EARTH
    if (temporal.w>0)
        depth = min(crown,depth*(.78+.42*group.b)+.065*deck*w.y);
#endif
    float sheet = smoothstep(bottom,bottom+.077,h)*(1-smoothstep(depth-.13,depth+.09,h));
    float foundation = body-.70+.41*deck-.93*(1-sheet);
    // Estimate the footprint before height taper. A dense bank can
    // have a thin optical surface even in the middle of the deck.
    float interior = smoothstep(.025,.265,mass)*saturate(.18+.48*w.y+.54*organized);
    float lobe = mass-(1-taper)*.68-.012*(1-deck);
    float overlap = saturate(1-abs(lobe-foundation)/.09);
    mass = max(lobe,foundation)+.0225*overlap*overlap;
    if (mass < -.14) return tower;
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
    float support = smoothstep(-.023,.09,mass);
    // In a close fly-by the kilometre-scale shape spans most of the
    // screen. Resolve its outer folds down to a few tens of metres.
    float range = length(p-eye.xyz)/style.x;
    float front = 1-smoothstep(550,1250,range);
    // Advect the fine scales with the larger lobes, turning each
    // octave away from the axes of the repeating cellular texture.
    float3 flowUV = q + (n.abr-.5)*.019 + (group.abr-.5)*.039;
    float4 folds = noise3(flowUV*2.15 + (n.abr-.5)*lerp(.035,.004,crisp));
    float relief = (folds.g-.49)*(.24+.078*crisp) + (folds.r-.5)*.074;
    // Carry coherent medium-scale folds out to the condensation front.
    relief += .15*(folds.g-.48)*rim;
    float calm = interior*(1-.48*smoothstep(.48,.79,folds.b));
    mass += lerp(relief,(folds.r-.5)*.21,calm)*(1-.46*organized);
    // Skip high-frequency erosion when mass is already outside the range
    // where fine detail can move bank/support off 0 or 1.
    [branch] if (fine && (front>0 ? mass<.35 : (mass>-.03 && mass<.29))) {
        float3 detailUV = flowUV*9.63 + (folds.abr-.5)*.127;
        float4 edge = noise3(mul(float3x3(.8,-.6,0,.48,.64,-.6,.36,.48,.8),detailUV));
        float erosion = (edge.g-.485)*lerp(.13,.16,crisp) + (edge.r-.5)*.05;
        // Use smooth turbulence inside the bank. Away from the
        // perimeter the small cellular lobes would read as a lattice.
        erosion = lerp(erosion,(edge.a-.5)*.057,calm);
        float3 beadUV = detailUV.zxy*3.53 + (edge.bra-.5)*.115;
        float4 bead = noise3(beadUV);
        mass += front*((bead.g-.54)*.045+(edge.g-.51)*.034)*(1-.45*calm);
        [branch] if (range<320) {
            float4 tuft = noise3(beadUV.yzx*2.62+(bead.bra-.5)*.09);
            mass += (tuft.g-.52)*.035*(1-smoothstep(70,320,range));
        }
        erosion += (bead.g-.50)*lerp(.038,.065,crisp)*(1-calm);
        mass += (min(0,erosion)+max(0,erosion)*smoothstep(-.03,.06,mass))*
                (1-.37*organized)*(1-.41*calm);
    }
    // Narrow the density ramp on rising crowns, keeping soft layer bases.
    float edgeSharpness = max(crisp,.68*rim);
    float bank = smoothstep(lerp(.018,.063,edgeSharpness),lerp(.145,.082,edgeSharpness),mass);
    // Let the detailed surface carry opacity at close range. The broad
    // support mask alone suppresses the protruding parts of each lobe.
    bank = lerp(bank,smoothstep(lerp(.050,.063,edgeSharpness),lerp(.064,.08,edgeSharpness),mass),front);
    support = lerp(support,smoothstep(.005,.060,mass),.75*front);
    bank *= 1+front*(2.35-1.55*crisp);
    if (cone>0) bank = smoothstep(.075-3*cone,.075+3*cone,mass);
    return max(tower,bank*(.035+.965*support)*(1+5.3*crisp*crisp)*taper*saturate(w.x*3));
}

float density(float3 p, float h, float4 w, bool fine, inout Cell cell) {
    return sampleDensity(p,h,w,fine,cell,0);
}

float altitude(float3 p) { return (length(p)-eye.w-layer.x)/(layer.y-layer.x); }

// Optical thickness along the light path. Increase sample spacing in the interior.
float2 optical(float3 p, float4 w, Cell cell, float lod, float phase, float jitterWeight) {
    // Space shadow probes more widely as the footprint grows. Retain
    // the full path budget for grazing rays and refresh weather sooner.
    float total=0, remote=0, dist=0, stride=lerp(57,141,lod)*style.x;
    [loop] for (int i=0; i<15; ++i) {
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

// Store direct sunlight at cloud base and three heights above it.
// Integrate the sunward shell only, even when the eye is above the deck.
float4 Transmission(Raster r) : SV_Target {
    float3 x,y,origin;
    sunBasis(x,y,origin);
    float3 p = origin + mapWidth()*(x*(r.uv.x-.5)+y*(r.uv.y-.5));
    float start = crossings(p,sun.xyz,eye.w).y;
    if (start < -1e9) return 1;
    float end = crossings(p,sun.xyz,eye.w+ceiling()).y;
    float ds = min((end-start)/24,2400*style.x);
    float4 tau=0;
    Cell cell=emptyCell();
    float4 w=0;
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

float shadowAt(float3 p) {
    float elev = dot(normalize(p),sun.xyz);
    if (elev<=0 || altitude(p)>shellHeight()) return 0;
    // Reuse the same blockers under a shaft and at its footprint.
    float blend=0, cached=0;
    if (temporal.z>0 && altitude(p)<0) {
        float2 uv = sunUV(p);
        blend = localWeight()*mapWeight(uv)*smoothstep(.01,.1,elev);
        cached = sun.w*smoothstep(0,.22,elev)*(1-sunMap.SampleLevel(wrapLinear,uv,0).x);
        if (blend>=1) return cached;
    }
    float2 span = crossings(p,sun.xyz,eye.w+ceiling());
    float start = max(0,crossings(p,sun.xyz,eye.w).y);
    float ds = min((span.y-start)/12,1400*style.x);
    float4 w = 0;
    Cell cell = emptyCell();
    float tau=0;
    [loop] for(int i=0;i<12;i++) {
        float3 q = p + sun.xyz*(start+(i+.5)*ds);
        if ((i%4)==0) w = weather(q);
        float rho = density(q,altitude(q),w,false,cell);
        tau += rho/(1+.56*ds*layer.w*rho);
    }
    return lerp(sun.w*smoothstep(0,.22,elev)*(1-exp(-tau*ds*layer.w*.68)),cached,blend);
}

// Bake one radial-altitude slice of the local tangent-space lighting volume.
// Horizontal UVs span the tangent plane around the anchor and Z spans
// [0, ceiling], keeping flat cloud decks aligned with slices everywhere on
// the sphere while storing the optical() sun path in RG16F.
float4 LightSlice(Raster r) : SV_Target {
    float x = (r.uv.x - .5) * lightEast.w;
    float y = (r.uv.y - .5) * lightEast.w;
    float R = eye.w + (lightInfo.x + .5) * lightInfo.y * lightNorth.w;
    float z = sqrt(max(1.0, R*R - x*x - y*y));
    float3 p = lightEast.xyz * x + lightNorth.xyz * y + lightUp.xyz * z;
    float4 w = weather(p);
    Cell cell = emptyCell();
    // Integer voxel hash avoids float32 sin() precision loss at Earth radius.
    uint3 v = uint3(uint2(r.pos.xy), uint(lightInfo.x));
    uint h = v.x*1597334677u ^ v.y*3812015801u ^ v.z*2246822519u;
    h = (h ^ (h >> 16)) * 2246822519u;
    h = (h ^ (h >> 13)) * 3266489917u;
    float phase = (h >> 8) / 16777216.0;
    float2 path = optical(p, w, cell, smoothstep(75000,240000,(length(eye.xyz)-eye.w)/style.x), phase, .3);
    return float4(path.x, path.y, 0, 1);
}

float3 lighting(float3 p, float h, float4 w, float mu, float distance, Cell cell, float sunPhase) {
    float elev = dot(normalize(p),sun.xyz);
    float day = smoothstep(-.105,.10,elev);
    float warm = 1-smoothstep(.045,.30,elev);
    float3 sunlight = lerp(float3(1.14,.99,.81),float3(1.83,1.01,.124),warm);
    float3 ambient = lerp(float3(.085,.197,.37),float3(.20,.465,.83),smoothstep(-.1,1.20,h));
    float fade = 0;
    float2 cached = 0;
    if (lightInfo.w > 0 && lightEast.w > 0) {
        float3 rel = p - lightUp.xyz * eye.w;
        float2 uv = float2(dot(rel, lightEast.xyz), dot(rel, lightNorth.xyz)) / lightEast.w + .5;
        float edge = max(abs(uv.x - .5), abs(uv.y - .5));
        // Close hits keep the procedural march: a 250 m horizontal voxel is too
        // coarse to carry the local shadow gradient across a nearby bank.
        fade = (1 - smoothstep(.40,.49,edge)) * smoothstep(2500,5000,distance)
             * step(0, dot(p, lightUp.xyz));
        if (fade > 0) {
            float alt = length(p) - eye.w;
            float wz = clamp(alt / lightNorth.w, .5 * lightInfo.y, 1 - .5 * lightInfo.y);
            cached = lightVolume.SampleLevel(wrapLinear, float3(uv, wz), 0).rg;
        }
    }
    float2 path = cached;
    [branch] if (fade < 1) {
        float2 direct = optical(p,w,cell,smoothstep(75000,240000,(length(eye.xyz)-eye.w)/style.x),
                                sunPhase,.3*smoothstep(1500,5500,distance/style.x));
        path = lerp(direct, cached, fade);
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
        float3 up = normalize(p);
        float3 side = sun.xyz-up*elev;
        // Integrate the skylight across a range of heights instead of
        // stamping two translated copies of the boundary on the underside.
        float3 a = p+(up*310+side*170)*style.x*(.45+1.1*sunPhase);
        float3 b = p+(up*1130-side*370)*style.x*(.61+.78*frac(sunPhase+.5));
        float nearCover = sampleDensity(a,altitude(a),w,false,cell,.028);
        float farCover = sampleDensity(b,altitude(b),w,false,cell,.065);
        float cover = 1-exp(-.235*nearCover-.165*farCover);
        sky *= lerp(1,1.37-.82*cover,smoothstep(.25,2,tau)*(1-smoothstep(24000,45000,distance/style.x)));
    }
    // Light scattered inside the local lobe can escape from its sides.
    // A separate bank in the light path also dims that broad source.
    float3 c = ambient*sky*(1-.28*cast) + sunlight*scattering*(.34+.38*saturate(2*elev))*(1-.64*cast);
    c += float3(.087,.070,.048)*smoothstep(.14,.95,h)*exp(-.36*tau)*(1-warm);
    // Diffuse return from a mixed land/ocean surface. Exposed bases
    // see the ground, while intervening cloud absorbs the return path.
    if (effects.y>0 && elev>0 && h>0 && h<.69 && tau>.14) {
        float3 below = p-normalize(p)*min(540*style.x,h*(layer.y-layer.x));
        float under = density(below,altitude(below),w,false,cell);
        float open = exp(-.91*under)*(1-smoothstep(.15,.69,h));
        float lit = .19+.81*irradiance(p);
        float3 albedo = float3(.116,.151,.187);
        c += effects.y*localWeight()*albedo*sunlight*lit*open*sqrt(elev)*smoothstep(.14,1,tau);
    }
    // Shadowed banks receive a broader, cooler distribution of
    // skylight. Their local contrast falls under an opaque anvil.
    float3 fill = float3(.055,.12,.215)*lerp(.31,1,smoothstep(.0,.5,elev));
    float shade = shelter*smoothstep(.05,.27,elev);
    c = lerp(c,fill*(.52+.48*sky),shade*.58);
    c = lerp(float3(.002,.004,.009),c,day);
    // Low sun scatters through a longer column of air. Let warm light
    // reach the distant banks while keeping nearby shadows blue.
    float air = 1-exp(-distance*(1+warm*.25)/64000);
    float3 horizon = lerp(float3(.29,.44,.68),float3(.295,.17,.08),warm*.93);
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
    [branch] if (temporal.w>0) return earthColumn(geographic(n),orbit.y).a;
#endif
    float3 q = curled*(eye.w/(380000*weatherScale()));
    float4 curl = noise3(q+.12);
    q += (curl.rba-.5)*.12;
    float mask = smoothstep(.49,.83,noise3(q).b);
    // Break up latitude-aligned streaks and fade the nearly edge-on sheet.
    q += .065*(noise3(n*(eye.w/(91000*style.x))).arb-.5);
    q.y *= 1.9;
    float streak = noise3(q*3.1).a*.68 + noise3(q*9.7).r*.32;
    return mask*smoothstep(.31,.79,streak)*.42;
}

// Thin ice veil above the liquid layer. Elongate across lines of latitude.
float4 cirrus(float3 p,float3 d,float surface,float above) {
    float2 ice = crossings(p,d,eye.w+iceHeight());
    float t = ice.x>0 ? ice.x : ice.y;
    if (t<=0 || t>=surface) return 0;
    float3 n = normalize(p+d*t);
    float a = iceMask(n,fronts(n))*lerp(smoothstep(.075,.34,abs(dot(n,d))),1,above)
              *lerp(exp(-t/120000),1,above);
    float e = dot(n,sun.xyz);
    float3 c = lerp(float3(1,.32,.14),float3(.85,.92,1),smoothstep(-.08,.29,e));
    return float4(display(c*smoothstep(-.15,.07,e)+.003)*a,a);
}

// Once a cloud cell becomes subpixel, integrate the coverage distribution
// over its projected footprint. Keep the same weather coordinates and sun.
float4 distantDeck(float3 p,float3 d,float footprint) {
    float3 n = normalize(p);
    float3 a = normalize(cross(n,abs(n.y)<.9 ? float3(0,1,0) : float3(1,0,0)));
    float3 b = cross(n,a);
    float3 q = fronts(n)*(eye.w/(88000*weatherScale()));
    // Break up stretched bands with detail in the unwarped body frame.
    float4 broken = noise3(n*(eye.w/(72000*style.x)));
    q += (broken.abr-.5)*.09;
    float gaps = (broken.r-.5)*.45 + (broken.g-.5)*.40;
    float4 w = weather(p);
    float sum = 0;
    [unroll] for(int i=0;i<9;i++) {
        float3 x = q + (a*(i%3-1) + b*(i/3-1))*min(.04,footprint/260000);
        float4 fold = noise3(x);
        float grain = noise3(x*3.75 + fold.bga*.19).r;
        float fieldValue = w.x + .10*w.y*smoothstep(.16,.55,w.x) + gaps + .43*(fold.b-.5) + .23*(fold.r-.5) + .25*(grain-.5);
        sum += smoothstep(.235,.85,fieldValue);
    }
    float coverage = sum/9;
    float e = dot(n,sun.xyz);
    float path = 1/max(.16,abs(dot(n,d)));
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

    // Stabilize the nearest lighting intervals. Fade the random offset
    // back in before the widening steps can trace bands across a bank.
    float x = lerp(index/count,u,smoothstep(5,16,index));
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
    if (temporal.w>0 && orbit.z<0) {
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
    float2 v = (local-.5)/.46;
    float y = 1-dot(v,v);
    if (y<-.18) return 0;
    float2 xz = v*sqrt(1+y);
    float3 n = float3(xz.x,r.uv.x<.5 ? y : -y,xz.y);
#ifdef ASVC_EARTH
    // Disk coordinates are already geographic. A strip always uses one
    // exact minute, independently of the frame that happens to bake it.
    [branch] if (temporal.w>0) {
        [branch] if (isReplay()) {
            // Bake the smooth typed 3D-Worley + cyclone global atlas into 3072x1536 Lambert hemispheres.
            ReplayCloud rc = replayFast(n, 5500.0);
            return float4(rc.cover.x, rc.cover.y, rc.lowTop, rc.iceAlpha);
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
    float3 q = curled*(eye.w/(88000*weatherScale()));
    float4 broken = noise3(n*(eye.w/(72000*style.x)));
    q += (broken.abr-.5)*.09;
    float4 fold = noise3(q);
    float grain = noise3(q*3.75+fold.bga*.19).r;
    float mass = w.x+.10*w.y*smoothstep(.16,.55,w.x)
               + dot(broken.rg-.5,float2(.45,.40))
               + dot(fold.br-.5,float2(.43,.23))+.25*(grain-.5);
    return float4(w.xy,smoothstep(.235,.85,mass),iceMask(n,curled));
}

float4 hemisphere(float3 n,float pole,float mip) {
    float2 uv = float2(.5-.25*pole,.5)+n.xz*float2(.23,.46)*rsqrt(1+pole*n.y);
    return lerp(weatherA.SampleLevel(wrapLinear,uv,mip),
                weatherB.SampleLevel(wrapLinear,uv,mip),orbit.y);
}

float4 atlas(float3 n,float footprint) {
#ifdef ASVC_EARTH
    [branch] if (temporal.w>0) {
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
    float mip = max(.35,log2(max(.001,pitch*512)));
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
    float nearCover = smoothstep(.17,.85,mass);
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
    [branch] if (temporal.w>0) return earthBank(n,w,footprint,farWeight,mid);
#endif
    [branch] if (farWeight>=1) return w.bb;
    float3 flow = float3(sin(style.z*5),cos(style.z*5),sin(style.z*3));
    float3 q = n*((eye.w+lerp(layer.x,layer.y,.33))/(16900*style.x)-.028*w.x)+.019*flow;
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
    float coverage = smoothstep(-.12,.22,mass)*smoothstep(.04,.28,w.x);
    return lerp(coverage,w.b,lerp(.32*regional,1,farWeight)).xx;
}

float surfaceDistance(float3 p,float3 d,float z) {
    float ground = crossings(p,d,eye.w).x;
    float surface = z/max(.01,dot(look.xyz,d));
    // Scaled atmosphere meshes can write depth outside the solid surface.
    // At low orbit a radius-only tolerance could swallow the camera's
    // entire depth range, including nearby vessels in scaled space.
    float tolerance = min(.3*ground,min(eye.w*.15,150000));
    if (look.w>0 && ground<1e9 && surface>ground-tolerance) surface=ground;
    if (ground>0) surface=min(ground,surface);
    return surface;
}

Result Orbit(Raster r) {
    Result o = (Result)0;
    float3 p = eye.xyz, d = rayAt(r.uv);
    float z = sceneZ(int2(r.uv*target.xy));
    o.guide.x=z;
    float2 upper = crossings(p,d,eye.w+iceHeight());
    float iceT = upper.x>0 ? upper.x : upper.y;
    if (iceT<=0) return o;
    float surface = surfaceDistance(p,d,z);
    // Base the cheap representation on the display pixel. A change
    // of internal resolution must not switch the underlying weather.
    float pixel = 2*length(dy.xyz)/target.y;
    float height = length(p)-eye.w;
    // Keep formation detail while the globe fills most of the view.
    // Project the tangent cone, including zoom, in units of frame height.
    float ratio = height/eye.w;
    float diameter = rsqrt(max(1e-6,ratio*(2+ratio)))/max(.001,length(dy.xyz));
    float farWeight = 1-smoothstep(.40,.82,diameter);
    int decks = 1;
#ifdef ASVC_EARTH
    if (temporal.w>0) decks = 2;
#endif
    float span = layer.y-layer.x;
    float midHeight = layer.x+1.04*span;
    // Composite back to front. The middle deck can remain visible
    // above terrain or beyond the tangent to the low deck.
    [loop] for (int i=0;i<decks;i++) {
        float bankHeight = decks==1 ? layer.x+.36*span : (i==0 ? layer.x+.24*span : midHeight);
        // Intersect the upper boundary first, even on rays that miss
        // the centre sphere. Restrict integration to the near chord.
        float halfDepth = decks==2 ? span*(i==0 ? .19 : .15) : 0;
        float2 lower = crossings(p,d,eye.w+bankHeight+halfDepth);
        float t = lower.x>0 ? lower.x : lower.y;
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
            float2 bank = 0;
            float replayTau = -1;
#ifdef ASVC_EARTH
            [branch] if (temporal.w>0 && isReplay()) {
                // Blend mipmapped 3072x1536 global atlas (at full-disc distance) with crisp
                // loop-free hardware-trilinear 3D Worley/billow synthesis at close orbit (420 km)!
                float3 gn = geographic(n);
                float4 atl = atlas(n, footprint);
                float nearW = 1-smoothstep(2200, 6800, footprint);
                if (nearW > .02) {
                    ReplayCloud rc = replayFast(gn, footprint);
                    float covNear = i==0 ? rc.cover.x : rc.cover.y;
                    float topNear = i==0 ? rc.lowTop : rc.midTop;
                    float tauNear = i==0 ? rc.lowTau : rc.midTau;
                    float covFar = i==0 ? atl.r : atl.g;
                    float topFar = i==0 ? atl.b : .55;
                    float cov = lerp(covFar, covNear, nearW);
                    float topN = lerp(topFar, topNear, nearW);
                    float tauFar = covFar*(24.0*covFar + 2.0);
                    replayTau = lerp(tauFar, tauNear, nearW);
                    bank = float2(cov, topN);
                } else {
                    float covFar = i==0 ? atl.r : atl.g;
                    float topFar = i==0 ? atl.b : .55;
                    float2 uv = geoUV(gn);
                    float4 rawL = layers0.SampleLevel(wrapLinear, uv, 0);
                    float lwpFar = rawL.a*rawL.a/max(.25, rawL.r);
                    replayTau = covFar*(135.0*lwpFar*(.55+.9*topFar) + 2.4*covFar);
                    bank = float2(covFar, topFar);
                }
                [branch] if (grazing>0) {
                    float tangent = length(p+d*t)-eye.w-bankHeight;
                    float rim = 1-smoothstep(halfDepth*(.70*bank.y-.4),halfDepth,tangent);
                    bank.x *= lerp(1,rim,grazing);
                }
            } else
#endif
            {
                bank = bankProfile(n,footprint,far,i);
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
            }
            float coverage = bank.x;
            float tau = replayTau>=0 ? replayTau : coverage*coverage*layer.w*(layer.y-layer.x)*.34;
            if (decks==2 && replayTau<0) tau *= .61+.78*bank.y;
            float opacity = replayTau>=0 ? saturate(coverage*(1-exp(-.58*tau*path)))
                                         : (1-exp(-tau*path))*(.60+.32*coverage);
            float3 tint = lerp(float3(1,.34,.14),float3(1,.97,.96),smoothstep(-.08,.26,e));
            float replayAlbedo = (tau*.16)/(1.05+tau*.16);
            float3 c = tint*(.25+.73*saturate(1.55*e))*(replayTau>=0 ? (.28+.78*replayAlbedo) : (.60+.42*coverage));
            float daylight = smoothstep(-.065,.085,e);
            float relief = 0;
#ifdef ASVC_EARTH
            if (temporal.w>0) {
                // The sun remains visible above the surface terminator.
                float h = bankHeight+((replayTau>=0 ? .52 : .38)*bank.y-.14)*span;
                float dip = sqrt(2*h/eye.w);
                daylight = smoothstep(-.014,.046,e+dip);
                relief = (1-smoothstep(.14,.49,e))*daylight;
                // Reconstruct a normal from the filtered height field
                // in world metres. Fade unstable slopes at the tangent.
                float3 crownPos = n*(eye.w+h);
                float3 normal = cross(ddx(crownPos),ddy(crownPos));
                normal *= rsqrt(max(1e-8,dot(normal,normal)));
                normal *= sign(dot(normal,n));
                float slopeLight = clamp(dot(normal,sun.xyz)-e,-.42,.42);
                float slopeGain = replayTau>=0 ? .72 : .51;
                c *= (.72+.48*bank.y)*(1+slopeGain*slopeLight*(1-grazing)*(1-smoothstep(.52,.94,e)));
            }
#endif
            [branch] if (((decks==1 && far<1 && e>0) || relief>0) && coverage>.01) {
                float reach = lerp(1800*style.x,clamp(2*footprint,6400,22000),relief);
                float3 toward = normalize(n+(sun.xyz-n*e)*(reach/eye.w));
                float2 blocker = bankProfile(toward,footprint,far,i);
                c *= 1+(1-far)*clamp(.29*(coverage-blocker.x),-.23,.12);
#ifdef ASVC_EARTH
                if (temporal.w>0) {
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
        if (sun.w>0 && surface<1e8) {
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
    if (iceT<surface) {
        float3 n = normalize(p+d*iceT);
        float alpha = atlas(n,iceT*pixel).a;
#ifdef ASVC_EARTH
        [branch] if (temporal.w>0 && isReplay()) {
            // Smooth near-orbit cirrus/eyewall evaluation blended with cached global atlas
            float nearIce = 1-smoothstep(2200, 6800, iceT*pixel);
            if (nearIce > .02) alpha = lerp(alpha, replayFast(geographic(n), iceT*pixel).iceAlpha, nearIce);
        } else if (temporal.w>0) {
            float3 m = oblique(geographic(n));
            float ice = earthTile(m*(eye.w/859950)+.062*sin(m.zxy*61),m*m,iceT*pixel/859950).b;
            alpha *= clamp(1+1.52*ice,.25,1.75);
        } else
#endif
        if (farWeight<1)
            alpha = lerp(iceMask(n,fronts(n)),alpha,farWeight);
        float e = dot(n,sun.xyz);
        float3 c = lerp(float3(1,.32,.14),float3(.85,.92,1),smoothstep(-.08,.29,e));
        float iceLight = smoothstep(-.15,.07,e);
#ifdef ASVC_EARTH
        if (temporal.w>0) iceLight = smoothstep(-.015,.085,e+sqrt(2*iceHeight()/eye.w));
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
float flightDepth(int2 pixel) {
    float z = sceneZ(pixel);
    return z<128 && look.w==0 && style.w==0 && orbit.x==0 ? 1e9 : z;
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

Result Volume(Raster r) {
    Result o;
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
    float z = flightDepth(int2(r.uv*target.xy));
    float surface = surfaceDistance(p,d,z);
    float height = length(p)-eye.w;
    float above = smoothstep(layer.y,layer.y+24000,height);
    float shadow=0;
    if (surface < 1e8 && sun.w>0) {
        shadow = shadowAt(p+d*surface) * lerp(exp(-surface/46000),.82,above);
    }
    o.guide = float4(z,shadow,0,0);
    float4 ice = cirrus(p,d,surface,above);
    float2 outer = crossings(p,d,eye.w+ceiling());
    float2 inner = crossings(p,d,eye.w);
    float4 air = style.w==0 ? shafts(p,d,crossings(p,d,eye.w+layer.x),surface) : 0;
    o.light = height>iceHeight() ? ice+air*(1-ice.a) : air+ice*(1-air.a);
    float start = max(0,outer.x), end = min(surface,outer.y);
    if (inner.x>0) end = min(end,inner.x);
    else start = max(start,inner.y);
    if (end <= start) return o;

    float footprint = start*2*length(dy.xyz)*options.x/target.y;
    // Fade out unresolved ray detail before switching entirely to
    // the filtered deck. Keep near and grazing flight views unchanged.
    float lod = smoothstep(95,650,footprint/style.x);
    float farBlend = smoothstep(180,1050,footprint/style.x);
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
        distant = distantDeck(p+d*clamp(t,start,end),d,footprint)*visible;
        if (farBlend>=1) {
            distant += air*(1-distant.a);
            o.light = ice + distant*(1-ice.a);
            o.guide.y *= .28;
            return o;
        }
    }
    float2 position = r.pos.xy + effects.zw; // Global pixel in a tiled reference render.
    uint2 pixel = uint2(int2(floor(position)));
    uint bits = pixel.x*1597334677u ^ pixel.y*3812015801u;
    bits = (bits ^ (bits >> 16))*2246822519u;
    bits = (bits ^ (bits >> 13))*3266489917u;
    // Distribute the four warp quartiles across each 2x2 quad.
    // A hashed permutation avoids aligning the strata into stripes.
    uint2 block = pixel >> 1;
    uint mix = block.x*2246822519u ^ block.y*3266489917u;
    mix = (mix ^ (mix >> 15))*1597334677u;
    uint index = (pixel.x&1u) + 2*(pixel.y&1u);
    uint stratum = (index ^ (mix>>30));
    float jitter = (stratum+(bits >> 8)/16777216.0)*.25;
    // The interleaved gradient repeats nearly every nine columns,
    // aliasing into stripes when the march visits every third pixel.
    // Use a separate avalanche for the within-interval position.
    uint phaseBits = (bits ^ (bits >> 16))*0x9e3779b9u;
    float phase = (phaseBits >> 8)/16777216.0;
    // Descending from above the bank, concentrate samples toward
    // the low deck. Keep the common horizon grid near the sea tangent.
    float slope = dot(d,normalize(p));
    float descent = smoothstep(layer.y*.72,layer.y,height)
                  * (1-smoothstep(-.115,-.042,slope))
                  * (1-smoothstep(ceiling(),2*ceiling(),height));
    // Vary the quadrature offsets independently, keeping the camera ray
    // fixed. Reduce displacement where the lower deck is thin.
    jitter = frac(jitter + temporal.y*.75487767);
    phase = frac(phase + temporal.y*.56984029);
    // Once the camera is above the entire shell, the endpoints already
    // bracket the layer. Randomly moving the interval grid also moves
    // its weather anchors by kilometres during a zoom without history.
    float overhead = smoothstep(ceiling(),2*ceiling(),height);
    jitter = lerp(jitter,.5,descent*.91);
    phase = lerp(phase,.5,descent*.58);
    jitter = lerp(jitter,.5,.965*overhead);
    phase = lerp(phase,.5,.86*overhead);
    float span = end-start;
    float budget = lerp(style.y,max(12,style.y*.38),max(lod,orbit.x));
    float stepCount = min(budget,max(1,span/(style.x*lerp(42,156,lod))));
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
    float grid = smoothstep(16000,48000,span/style.x)*(1-smoothstep(15000,32000,height/style.x));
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
    bias = lerp(bias,.993,grid);
    close = lerp(close,1,grid);
    // Reduce displacement on the shared grid. A constant
    // warp fraction moves adjacent probes kilometres apart at the limb.
    warp *= lerp(1,.013,grid);
    float stable = inside*smoothstep(700,1700,span/style.x)*smoothstep(12,24,stepCount);
    stable *= 1-descent;
    float t = start;
    float mu = dot(d,sun.xyz);
    float transmission = 1;
    float3 light = 0;
    // Interpolate weather in distance, including the secondary sample.
    // Holding a value for four strides creates contours on long slanted rays.
    float4 wa = 0, wb = weather(p+d*start);
    float ta = start, tb = start;
    Cell cell = emptyCell();
    float visibility = 0, rangeSum = 0;
    float lastLit = -1e6;
    float3 radiance = 0;
    [loop] for(int i=0;i<(int)style.y && t<end;i++) {
        float u = rayFraction(i+1,stepCount,shift,bias,close,warp,anchor,nearRate);
        u += .46*descent*u*(1-u);
        float next = min(end,start + nearBoundary(i+1,extent*u + tail*pow(u,8),stable));
        float stride = max(next-t,0);
        if ((i&3)==0) {
            float boundary = rayFraction(i+4,stepCount,shift,bias,close,warp,anchor,nearRate);
            boundary += .46*descent*boundary*(1-boundary);
            ta = tb;
            wa = wb;
            tb = start + nearBoundary(i+4,extent*boundary + tail*pow(boundary,8),stable);
            wb = weather(p+d*tb);
        }
        // Integrate transmittance front to back. Keep the representative
        // lighting point on the first cloud even if a second bank is denser.
        float invSpan = rcp(max(.01,tb-ta));
        // Subdivide nearby long intervals before testing for a hit.
        // Cap work near walls independently of output resolution.
        int samples = stride>150*style.x && jitter>smoothstep(.58,.86,lod) ? 2 : 1;
        if (t<16000*style.x && inside>.1)
            samples = min(4,1+(int)(stride/(72*style.x)));
        // Only subdivide long intervals. The probes share a single
        // lighting evaluation and the same interpolated weather.
        samples = max(samples,min(5,(int)ceil(grid*stride/(style.x*1050))));
        if (inside>0 && t<850*style.x)
            samples = max(samples,min(5,(int)ceil(stride/(style.x*12+.11*t))));
        // At low budgets a single probe can stand in for a kilometre
        // of cloud. Split those intervals before deciding they are empty.
        samples = max(samples,min(5,(int)ceil(descent*stride/(155*style.x))));
        float ds = stride/samples;
        float travel = 0, opacity = 0;
        [loop] for (int j=0;j<samples;j++) {
            float offset = lerp(.5,phase,smoothstep(35,160,ds/style.x));
            offset = lerp(offset,.5,grid*.84);
            float sampleT = t+(j+offset)*ds;
            float3 q = p+d*sampleT;
            float4 w = lerp(wa,wb,saturate((sampleT-ta)*invSpan));
            float rho = density(q,flightHeight(q,sampleT,slope,height),w,sampleT<70000,cell);
            // Refine visible, optically thick intervals before extinction saturates.
            // During high zoom the visible cloud top can lie beyond
            // the local refinement radius. Resolve that first hit too,
            // until the distant coverage model takes over.
            if (transmission>.25 && ds>105*style.x && rho*ds*layer.w>.105 &&
                (sampleT<38000*style.x || (overhead>.5 && lod<.65))) {
                int count = ds<250*style.x ? 2 : 3;
                float sub = ds/count;
                [loop] for (int k=0;k<count;k++) {
                    float pos = t+j*ds+(k+.25+.5*phase)*sub;
                    float3 x = p+d*pos;
                    float local = density(x,flightHeight(x,pos,slope,height),w,sampleT<70000 || overhead<.5,cell);
                    float weight = (1-opacity)*(1-exp(-local*sub*layer.w));
                    travel += pos*weight;
                    opacity += weight;
                    if (opacity>.96) break;
                }
            } else if (rho>0) {
                float weight = (1-opacity)*(1-exp(-rho*ds*layer.w));
                travel += sampleT*weight;
                opacity += weight;
            }
            if (opacity>.96) break;
        }
        t = next;
        if (opacity>0) {
            float hit = travel/opacity;
            float3 q = p+d*hit;
            float h = altitude(q);
            float4 w = lerp(wa,wb,saturate((hit-ta)*invSpan));
            float airPath = lerp(hit, min(30000,3600/max(.07,abs(dot(normalize(q),d)))),above);
            // Share a light ray across adjacent samples inside the same
            // lobe. Keep the first visible surface and separated banks fresh.
            // In the deck the first lit sample can be much brighter than
            // the adjacent interior. Reusing it biases the entire ray.
            if (orbit.z<2 || inside>0 || hit-lastLit>style.x*lerp(75,235,1-transmission)) {
                radiance = lighting(q,h,w,mu,airPath,cell,lerp(frac(jitter+phase),.5,overhead));
                lastLit = hit;
            }
            light += radiance*(transmission*opacity);
            rangeSum += hit*(transmission*opacity);
            // Atmospheric perspective belongs in radiance. Preserve
            // extinction through a thick bank in front of the sky/sea
            // seam, then merge the most distant silhouettes into haze.
            // A distant, optically thick tower must still hide the horizon.
            // The longer sight line changes its colour, not its extinction.
            float high = smoothstep(.82,1.16,h);
            float remote = smoothstep(95000,220000,airPath);
            visibility += transmission*opacity*(1-.87*remote*(1-high));
            transmission *= 1-opacity;
            if (transmission < .008) break;
        }
    }
    float a = 1-transmission;
    o.guide.z = rangeSum/max(a,1e-5);
    float3 c = light/max(a,1e-5);
    float4 low = lerp(float4(display(c)*visibility,visibility),distant,farBlend);
    o.guide.y *= 1-.72*farBlend;
    if (height < layer.x) low = air+low*(1-air.a);
    else low += air*(1-low.a);
    o.light = height > iceHeight() ? ice+low*(1-ice.a) : low+ice*(1-low.a);
    return o;
}

// After baking, orbit.z selects the grid for both parts of the blend.
int2 updateOffset(int stride) {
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

Result March(Raster r) {
    if (orbit.z>1) {
        int stride = int(orbit.z);
        float2 size = ceil(target.xy/options.x);
        r.pos.xy = min(int2(r.pos.xy)*stride+updateOffset(stride),int2(size)-1)+.5;
        r.uv = r.pos.xy/size;
    }
    Result v = Volume(r);
    [branch] if (orbit.x>0) {
        Result shell = Orbit(r);
        v.light = lerp(v.light,shell.light,orbit.x);
        v.guide.y = lerp(v.guide.y,shell.guide.y,orbit.x);
        // Zero is a missing hit, not a point at the eye. Interpolating
        // it would pull kilometre-scale ranges down to metres at either
        // end of the blend, invalidating history even in light wind.
        v.guide.z = v.guide.z>0 && shell.guide.z>0
            ? lerp(v.guide.z,shell.guide.z,orbit.x) : max(v.guide.z,shell.guide.z);
    }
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
                        dot(v,oldDy.xyz)/dot(oldDy.xyz,oldDy.xyz))/forward;
    if (any(abs(ndc)>1-1/size)) return fallback;
    float2 old = ranges.SampleLevel(wrapLinear,ndc*float2(.5,-.5)+.5,0).xy;
    // A missing depth sample still receives shadows on the planet sphere.
    float expected = depthZ>=1e8 ? depthZ : forward;
    return abs(old.x-expected)<.08*expected ? old.y : fallback;
}

Result Accumulate(Raster r) {
    int2 pixel = int2(r.pos.xy);
    float2 size = ceil(target.xy/options.x);
    int2 extent = int2(size);
    int2 center = pixel;
    bool fresh = true;
    float2 residualPixel = 0;
    if (orbit.z>1) {
        int stride = int(orbit.z);
        int2 offset = updateOffset(stride);
        extent = (extent+stride-1)/stride;
        float2 at = float2(pixel-offset)/stride;
        center = clamp(int2(floor(at+.5)),0,extent-1);
        residualPixel = at-center;
        fresh = all(pixel==min(center*stride+offset,int2(size)-1));
    }
    float4 guide = info.Load(int3(center,0));
    float4 current = cloud.Load(int3(center,0));
    Result o;
    o.light = current;
    o.guide = guide;
    if (temporal.x==0) return o;
    float4 estimate=0;
    float2 guides=0;
    float rangeWeight=0;
    float total=0;
    // Match March's centre calculation exactly. Interpolated UVs
    // round to opposite sides of an integer texel at even divisors.
    if (!fresh) guide.x=flightDepth(int2(((float2(pixel)+.5)/size)*target.xy));
    // A thin cloud may fall between samples on one frame. Use only its
    // neighbours' range to reproject that miss, never their radiance.
    float4 lo=current, hi=current;
    float nearest=1e10;
    float3 residual=0;
    float support=0;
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
        float k = exp2(-3*dot(delta,delta));
        // A sky/terrain discontinuity behind an opaque cloud does
        // not invalidate the cloud. Otherwise a sub-grid miss can
        // leave a transparent line along the horizon.
        bool inFront = range>0 && range<.75*min(sampleGuide.x,guide.x);
        if (!inFront && abs(sampleGuide.x-guide.x)>.08*min(sampleGuide.x,guide.x)) k=0;
        estimate += k*c;
        guides += k*sampleGuide.yz;
        if (range>0) rangeWeight+=k;
        total += k;
        if (range>0) nearest=min(nearest,range);
    }
    current.rgb += residual*(.87*smoothstep(.74,.99,current.a)/support);
    if (!fresh) {
        if (total<.0001) {
            // A steep depth gradient at the limb can reject every sparse
            // neighbour. Leave the fallback empty but still check history.
            current=0;
            guide.yz=0;
            nearest=1e10;
        } else {
            current = estimate/total;
            // A miss has zero opacity but no measured distance. Counting
            // its weight in the range average puts distant wisps next to
            // the camera and triggers a false parallax rejection in wind.
            guide.y = guides.x/total;
            guide.z = rangeWeight>.0001 ? guides.y/rangeWeight : 0;
        }
        if (sun.w>0 && orbit.x==0)
            guide.y = previousShadow(r.uv,size,guide.x,guide.y);
        o.guide = guide;
    }
    o.light = current;
    // Above the shell and in the flight/orbit blend, the ice veil and distant
    // deck can be visible even where the volume has no density hit.
    // Reproject them at the near shell, including clear observations
    // just outside its tangent. Otherwise the rotating grid is visible.
    bool sparse = orbit.z>=3 || (orbit.z==2 && orbit.x>0);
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
    // For a sparse sky ray with no nearby cloud, fall back to the
    // previous range as a reprojection estimate.
    if (guide.z<=0) {
        if (sparse && (nearest>=1e10 || nearest*dot(rayAt(r.uv),look.xyz)>guide.x)) {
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
    float3 v = shift + rayAt(r.uv)*guide.z;
    float forward = dot(v,oldLook.xyz);
    if (forward<=0) return o;
    float2 ndc = float2(dot(v,oldDx.xyz)/dot(oldDx.xyz,oldDx.xyz),
                        dot(v,oldDy.xyz)/dot(oldDy.xyz,oldDy.xyz))/forward;
    float2 uv = ndc*float2(.5,-.5)+.5;
    if (any(abs(ndc)>=1-1/size)) return o;
    float4 old = ranges.Load(int3(int2(uv*size),0));
    // Never reuse sky through a spacecraft or a newly uncovered surface.
    if (old.z<=0) return o;
    bool sameSurface = abs(old.x-guide.x)<=.08*min(old.x,guide.x);
    // As the limb moves behind a bank, scene depth can jump between
    // sky and ocean. Keep the bank only if it clears both surfaces.
    float zNear = min(old.x,guide.x);
    bool distant = zNear>30000;
    if (!sameSurface && !(sparse && distant &&
        max(old.z,guide.z)*dot(rayAt(r.uv),look.xyz)<.95*zNear)) return o;
    float mismatch = abs(old.z-length(v))/max(100,min(old.z,guide.z));
    float parallax = length(shift)*size.y/max(100,guide.z*length(dy.xyz));
    float confidence = 1-smoothstep(.12,.75,mismatch*saturate(parallax*.5));
    // A single optical centroid cannot follow both the front and back
    // of a translucent bank during a dolly. As their projections split,
    // prefer this frame's observations. A pure rotation needs no penalty.
    float separation = parallax * saturate(1-current.a*.75);
    float refresh = smoothstep(1.5,12,separation);
    confidence *= 1-.86*refresh;
    float4 prior = history.SampleLevel(wrapLinear,uv,0);
    float motion = length((uv-r.uv)*size);
    [branch] if (sparse && motion>.005 && motion<3 && (old.z<.8*old.x || distant)) {
        float4 cubic = sampleHistory(uv,size);
        // Limit ringing and keep empty pixels transparent.
        prior += clamp(cubic-prior,-.035,.035);
        prior = prior.a>0 ? prior/max(1,prior.a) : 0;
    }

    // Bound the old sample by today's neighbourhood when a foreground lobe
    // moves independently of the more distant cloud visible behind it.
    // A sparse neighbourhood rarely bounds thin wisps. Tighten the
    // clamp only as motion increases, keeping the depth checks above.
    float trust = sparse ? 1-smoothstep(.25,3,motion) : 0;
    prior = lerp(clamp(prior,lo-.025,hi+.025),prior,trust);
    o.guide.w = min(temporal.x,old.w+1)*confidence;
    float weight = o.guide.w/(o.guide.w+1);
    if (!fresh) {
        // The history already contains an observation for this pixel.
        // Avoid integrating the spatial estimate as a fresh ray.
        weight = confidence;
        o.guide.w = old.w*confidence;
        if (orbit.x>0 && sameSurface) o.guide.y = lerp(guide.y,old.y,confidence);
        o.guide.z = lerp(guide.z,max(0,old.z-dot(shift,rayAt(r.uv))),confidence);
    }
    o.light = lerp(current,prior,weight);
    return o;
}

float4 composite(float4 sum,float shade,float z,float2 uv) {
    if (style.w==1) return float4(sum.aaa,1);
    if (style.w==2) return float4((saturate(log2(max(1,z))/20)).xxx,1);
    if (style.w==3) return float4(shade.xxx,1);
    if (style.w==4) return float4(rayAt(uv)*.5+.5,1);
    // Fill the gap between the stock, unfogged terrain and the sky at the
    // limb. Integrate only the last few kilometres of dense lower atmosphere.
    float3 d = rayAt(uv);
    float t = surfaceDistance(eye.xyz,d,z);
    // A long grazing path through the lower atmosphere obscures the
    // surface contrast. Fade the volume shadow only, preserving the
    // orbital pass and the opacity of the cloud in front of the sky.
    if (shade>0 && t>150000 && orbit.x<1 && length(eye.xyz)>eye.w+ceiling()) {
        float cosine = saturate(-dot(normalize(eye.xyz+d*t),d));
        shade *= lerp(1,smoothstep(0,.20,cosine),(1-orbit.x)*smoothstep(150000,480000,t));
    }
    // Continue haze above the limb along the tangent to avoid a hard cutoff.
    float closest = max(0,-dot(eye.xyz,d));
    float tangentHeight = max(0,length(eye.xyz+d*closest)-eye.w);
    // Stock sky rays looking up still traverse the haze layer. Integrate
    // that part behind the clouds, then the nearer path over the result.
    float altitudeEye = length(eye.xyz)-eye.w;
    if (options.z>0 && t>closest+1700 && altitudeEye<14500) {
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
    if (options.z>0 && t>1700 && tangentHeight<7500) {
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
    // Ground shadows attenuate the terrain behind the air column.
    sum.a += (1-sum.a)*shade;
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
// Diagnostic global equirectangular cloud atlas view (style.w == 7)
float4 GlobalAtlas(Raster r) : SV_Target {
    float lon = (r.uv.x-.5)*6.28318530718;
    float lat = (.5-r.uv.y)*3.14159265359;
    float cl = cos(lat);
    float3 gn = float3(cl*cos(lon), sin(lat), cl*sin(lon));
    float foot = max(2500.0, 40075000.0*max(.2,cl)/max(1.0,target.x));
    ReplayCloud rc = replayFast(gn, foot);
    float3 col = float3(.024,.054,.105);
    float alb0 = (rc.lowTau*.16)/(1.05+rc.lowTau*.16);
    float a0 = saturate(rc.cover.x*(1-exp(-.62*rc.lowTau)));
    float sl0 = clamp((ddx(rc.lowTop)-ddy(rc.lowTop))*7.0, -.22, .22);
    float3 c0 = float3(.96,.98,1.0)*(.28+.76*alb0)*(.82+.34*rc.lowTop)*(1+sl0);
    col = lerp(col, c0, a0);
    float alb1 = (rc.midTau*.16)/(1.05+rc.midTau*.16);
    float a1 = saturate(rc.cover.y*(1-exp(-.60*rc.midTau)));
    float sl1 = clamp((ddx(rc.midTop)-ddy(rc.midTop))*6.0, -.18, .18);
    float3 c1 = float3(.95,.97,1.0)*(.30+.74*alb1)*(.86+.26*rc.midTop)*(1+sl1);
    col = lerp(col, c1, a1);
    float3 c2 = float3(.93,.96,1.0)*(.68+.34*rc.iceAlpha);
    col = lerp(col, c2, rc.iceAlpha*.92);
    return float4(display(col), 1);
}
#endif

float4 Resolve(Raster r) : SV_Target {
    float z = sceneZ(int2(r.pos.xy));
    [branch] if (z<128 && look.w==0 && style.w==0 && orbit.x==0) {
        float height = length(eye.xyz)-eye.w;
        if (height<layer.x-256 || height>ceiling()+256) return 0;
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
    if (options.x==1) full = lerp(full,12,orbit.x);
    int reach = options.x==1 ? 2 : 1;
    [loop] for(int j=-reach;j<=reach;j++) [loop] for(int i=-reach;i<=reach;i++) {
        int2 pix = clamp(center+int2(i,j),0,int2(size)-1);
        float4 g = info.Load(int3(pix,0));
        float delta = abs(z-g.x)/max(1,min(z,g.x));
        float2 filter = float2(i,j)-uv;
        float4 sampleCloud = cloud.Load(int3(pix,0));
        float radius = lerp(2.1,1.12,smoothstep(.2,.86,sampleCloud.a));
        radius *= 1+1.2*saturate(min(temporal.x,g.w)/6);
        // Widen the existing footprint for noisy, thin wisps only.
        float lowBudget = (orbit.z>=3 && options.x>1) ? 1-smoothstep(48,80,style.y) : 0;
        radius = lerp(radius,1.4,lowBudget*(1-smoothstep(.08,.45,sampleCloud.a)));
        float k = exp2(-(options.x==1 ? full : radius)*dot(filter,filter));
        float surfaceWeight = k/(1+min(delta,1000)*24);
        shade += surfaceWeight*g.y;
        shadeWeight += surfaceWeight;
        // When dense cloud sits well in front of both surfaces, a depth
        // discontinuity behind it should only affect the ground shadow.
        float foreground = g.z>0 ? 1-smoothstep(.5,.75,g.z/max(1,min(z,g.x))) : 0;
        k = lerp(surfaceWeight,k,foreground*smoothstep(.65,.95,sampleCloud.a));
        if (options.x==1) {
            // A rim has a consistent direction across the footprint.
            // Randomly scattered highlights have variance but little
            // net slope. Only narrow the filter for coherent edges.
            float luma = dot(sampleCloud.rgb,float3(.21,.72,.07));
            gradient += filter*(k*luma);
            second += k*luma*luma;
            float tight = k*k*k;
            inner += tight*sampleCloud;
            innerWeight += tight;
        }
        sum += k*sampleCloud;
        weight += k;
    }
    sum /= max(weight,1e-6);
    if (options.x==1 && innerWeight>.001) {
        float avg = dot(sum.rgb,float3(.21,.72,.07));
        float variance = max(0,second/weight-avg*avg);
        float strength = dot(gradient,gradient)/(weight*weight);
        float coherence = smoothstep(.28,.98,strength/(.00021+variance));
        sum = lerp(sum,inner/innerWeight,coherence*detail*.8);
    }
    shade /= max(shadeWeight,1e-6);
    if (weight<.0001 && z<layer.x*.7) { sum=0; shade=0; }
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
    float2 center = float2(dot(sun.xyz,dx.xyz),dot(sun.xyz,dy.xyz))/(scale*facing);
    float2 uv = .5 + center*float2(.5,-.5);
    if (any(uv<0) || any(uv>1)) return 0;
    float2 edge = .5*options.x/target.xy;
    float2 disk = .00165*rsqrt(scale)/facing;
    float opacity = 0;
    [unroll] for(int i=-1;i<=1;i++) [unroll] for(int j=-1;j<=1;j++)
        opacity += cloud.SampleLevel(wrapLinear,clamp(uv+float2(i,j)*disk,edge,1-edge),0).a;
    return float4(0,0,0,saturate(opacity/9));
}
