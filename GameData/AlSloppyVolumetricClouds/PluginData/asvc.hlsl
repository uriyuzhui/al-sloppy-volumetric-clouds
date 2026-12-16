// All distances are metres in a rotating, body-centred coordinate system.
cbuffer Frame : register(b0) {
    float4 eye, dx, dy, look, sun, layer, style, options, target;
};
Texture3D<float4> field : register(t0);
Texture2D<float> depth : register(t1);
Texture2DMS<float> depthMS : register(t2);
Texture2D<float4> cloud : register(t3);
Texture2D<float2> info : register(t4);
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

float3 fronts(float3 n) {
    float3 shear = noise3(n*1.85).abr-.5;
    n = normalize(n+shear*.052);
    n = curlFront(n,normalize(float3(.38,.56,.74)),4.4);
    n = curlFront(n,normalize(float3(-.75,-.49,.44)),-4);
    n = curlFront(n,normalize(float3(.53,-.56,-.63)),-3.7);
    n = curlFront(n,normalize(float3(-.47,.56,-.72)),4.5);
    return n;
}

float weather(float3 p) {
    float3 n = normalize(p);
    float3 q = fronts(n) * (eye.w/(550000*weatherScale()));
    float4 warp = noise3(q);
    float3 f = q + (warp.abr-.5)*.15;
    float frontal = noise3(f + .27).b;
    float pockets = noise3(f*4.7).a;
    float belts = -.042*cos(n.y*10.7);
    return saturate(layer.z + (frontal-.5)*1.23 + (pockets-.5)*.44 + belts);
}

float density(float3 p, float h, float w, bool fine) {
    if (h <= 0 || h >= 1 || w < .035) return 0;
    // Stretch lower frequencies vertically in convective areas. Keep surface
    // detail isotropic and advect it at a slightly different rate.
    float3 q = p / (16900*style.x);
    float3 main = q - normalize(p)*h*w*.084;
    float3 flow = float3(sin(style.z*41),cos(style.z*41),sin(style.z*19));
    q += flow*.031;
    float4 n = noise3(main);
    float crown = .26 + .72*smoothstep(.26,.84,w);
    float taper = smoothstep(.0,.085,h) * (1-smoothstep(crown*.33,crown,h));
    float mass = n.r + .34*(n.g-.48) + .66*(w-.5) - .506 - (1-taper)*.68;
    if (mass < -.14) return 0;
    float4 folds = noise3(q*3.31 + (n.abr-.5)*.135);
    mass += (folds.g-.49)*.29 + (folds.r-.5)*.12;
    if (fine) {
        float4 edge = noise3(q*12.3 + folds.abr*.24);
        mass += (edge.g-.485)*.13 + (edge.r-.5)*.05;
    }
    return smoothstep(.018,.168,mass)*taper*saturate(w*3);
}

float altitude(float3 p) { return (length(p)-eye.w-layer.x)/(layer.y-layer.x); }

// Optical thickness along the light path. Increase sample spacing in the interior.
float optical(float3 p, float w) {
    float total=0, dist=0, stride=84*style.x;
    [loop] for (int i=0; i<10; ++i) {
        float3 q = p + sun.xyz*(dist + stride*.46);
        float h = altitude(q);
        if (h>=1 && dot(q,sun.xyz)>0) break;
        // A distant bank may have different coverage than the receiver.
        if (i==5 || i==7 || i==9) w = weather(q);
        total += density(q,h,w,i<2)*stride;
        if (total*layer.w>5) break;
        dist += stride;
        stride = min(stride*1.65,1700*style.x);
    }
    return total*layer.w;
}

float shadowAt(float3 p) {
    float elev = dot(normalize(p),sun.xyz);
    if (elev<=0 || altitude(p)>1) return 0;
    float2 span = crossings(p,sun.xyz,eye.w+layer.y);
    float start = max(0,crossings(p,sun.xyz,eye.w+layer.x).y);
    float ds = min((span.y-start)/9,1300);
    float w = weather(p + sun.xyz*(start+ds*4));
    float tau=0;
    [unroll] for(int i=0;i<9;i++) {
        float3 q = p + sun.xyz*(start+(i+.5)*ds);
        tau += density(q,altitude(q),w,false);
    }
    return sun.w*smoothstep(0,.22,elev)*(1-exp(-tau*ds*layer.w*.68));
}

float3 lighting(float3 p, float h, float w, float rho, float mu, float distance) {
    float elev = dot(normalize(p),sun.xyz);
    float day = smoothstep(-.105,.10,elev);
    float warm = 1-smoothstep(-.05,.29,elev);
    float3 sunlight = lerp(float3(1,.962,.89),float3(1.45,.79,.23),warm);
    float3 ambient = lerp(float3(.115,.164,.255),float3(.39,.51,.69),saturate(h*1.6));
    float tau = optical(p,w);
    float edge = 1.0 / (1.04 - .98*mu);
    float phase = .73 + .18*mu*mu + .093*edge;
    // Local optical depth also attenuates skylight in dense cores.
    float core = 1-exp(-2.6*tau);
    ambient *= lerp(.96,.30,core)*lerp(float3(1,1,1),float3(.87,.61,.37),warm);
    float bounce = .23*exp(-1.7*tau) + .045*exp(-.38*tau);
    float scattering = 1.45*phase*exp(-3.1*tau) + bounce + warm*(.09*exp(-.22*tau)+.73*exp(-1.25*tau));
    float3 c = ambient*(.76+.18*rho) + sunlight*scattering*(.46+.34*saturate(2*elev));
    c = lerp(float3(.002,.004,.009),c,day);
    float air = 1-exp(-distance/68000);
    float3 horizon = lerp(float3(.43,.665,.93),float3(.97,.61,.32),warm*.75);
    return lerp(c, horizon*day + .004, air*.84);
}

float3 display(float3 c) {
    // Soft shoulder keeps detail in sunlit crowns.
    c = min(c,.66) + .34*(1-exp(-max(c-.66,0)*2.94));
    return (options.y<.5 && target.w<.5) ? pow(max(c,0),1/2.2) : c;
}

// Thin ice veil above the liquid layer. Elongate across lines of latitude.
float4 cirrus(float3 p,float3 d,float surface,float above) {
    float2 ice = crossings(p,d,eye.w+layer.y+3600*style.x);
    float t = ice.x>0 ? ice.x : ice.y;
    if (t<=0 || t>=surface) return 0;
    float3 n = normalize(p+d*t);
    float3 q = fronts(n)*(eye.w/(380000*weatherScale()));
    float4 curl = noise3(q+.12);
    q += (curl.rba-.5)*.12;
    float mask = smoothstep(.49,.83,noise3(q).b);
    q.y *= 3.6;
    float streak = noise3(q*3.1).a*.68 + noise3(q*9.7).r*.32;
    float a = mask*smoothstep(.31,.79,streak)*.42*lerp(exp(-t/120000),1,above);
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
    float gaps = (broken.r-.5)*.34 + (broken.g-.5)*.28;
    float w = weather(p);
    float sum = 0;
    [unroll] for(int i=0;i<9;i++) {
        float3 x = q + (a*(i%3-1) + b*(i/3-1))*min(.04,footprint/260000);
        float4 fold = noise3(x);
        float grain = noise3(x*3.75 + fold.bga*.19).r;
        float fieldValue = w + gaps + .43*(fold.b-.5) + .23*(fold.r-.5) + .25*(grain-.5);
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

struct Result { float4 light : SV_Target0; float2 guide : SV_Target1; };
Result March(Raster r) {
    Result o;
    float3 p = eye.xyz, d = rayAt(r.uv);
    float z = sceneZ(int2(r.uv*target.xy));
    float ground = crossings(p,d,eye.w).x;
    float surface = z/max(.01,dot(look.xyz,d));
    // Scaled atmosphere meshes can write depth outside the solid surface.
    if (look.w>0 && ground<1e9 && surface>ground-eye.w*.15) surface=ground;
    if (ground > 0) surface = min(ground,surface);
    float height = length(p)-eye.w;
    float above = smoothstep(layer.y,layer.y+24000,height);
    float shadow=0;
    if (surface < 1e8 && sun.w>0) {
        shadow = shadowAt(p+d*surface) * lerp(exp(-surface/46000),.82,above);
    }
    o.guide = float2(z,shadow);
    float4 ice = cirrus(p,d,surface,above);
    o.light = ice;
    float2 outer = crossings(p,d,eye.w+layer.y);
    float2 inner = crossings(p,d,eye.w+layer.x);
    float start = max(0,outer.x), end = min(surface,outer.y);
    if (inner.x>0) end = min(end,inner.x);
    else start = max(start,inner.y);
    if (end <= start) return o;

    float footprint = start*2*length(dy.xyz)*options.x/target.y;
    float farBlend = smoothstep(180,1200,footprint/style.x);
    float4 distant = 0;
    if (farBlend>0) {
        distant = distantDeck(p+d*lerp(start,end,.66),d,footprint);
        if (farBlend>=1) {
            o.light = ice + distant*(1-ice.a);
            o.guide.y *= .28;
            return o;
        }
    }
    uint2 pixel = uint2(r.pos.xy);
    uint bits = pixel.x*1597334677u ^ pixel.y*3812015801u;
    bits = (bits ^ (bits >> 16))*2246822519u;
    float jitter = (bits >> 8)/16777216.0;
    float span = end-start;
    float stepCount = min(style.y,max(1,span/(42*style.x)));
    float bias = (1-above)*smoothstep(8000,60000,span)*.91;
    jitter = lerp(.5,jitter,.43+.57*smoothstep(130,600,span/stepCount));
    float t = start;
    float mu = dot(d,sun.xyz);
    float transmission = 1;
    float3 light = 0;
    float w = 0;
    float visibility = 0;
    [loop] for(int i=0;i<(int)style.y && t<end;i++) {
        float u = saturate((i+1)/stepCount);
        float next = start + span*lerp(u,u*u,bias);
        float stride = max(next-t,0);
        float3 q = p+d*(t+jitter*stride);
        t = next;
        if ((i&3)==0) w = weather(q);
        float h = altitude(q);
        float rho = density(q,h,w,t < 70000);
        if (stride>190*style.x) {
            float3 q2 = p+d*(t-stride*frac(.5-jitter));
            float rho2 = density(q2,altitude(q2),w,false);
            if (rho2>rho) { q=q2; h=altitude(q); }
            rho = .5*(rho+rho2);
        }
        if (rho>0) {
            float opacity = 1-exp(-rho*stride*layer.w);
            float airPath = lerp(t, min(30000,3600/max(.07,abs(dot(normalize(q),d)))),above);
            light += lighting(q,h,w,rho,mu,airPath)*(transmission*opacity);
            visibility += transmission*opacity*exp(-airPath*airPath/3.8e9);
            transmission *= 1-opacity;
            if (transmission < .008) break;
        }
    }
    float a = 1-transmission;
    float3 c = light/max(a,1e-5);
    float4 low = lerp(float4(display(c)*visibility,visibility),distant,farBlend);
    o.guide.y *= 1-.72*farBlend;
    o.light = height > layer.y ? ice+low*(1-ice.a) : low+ice*(1-low.a);
    return o;
}

float4 Resolve(Raster r) : SV_Target {
    float z = sceneZ(int2(r.pos.xy));
    float2 size = ceil(target.xy/options.x);
    float2 f = r.uv*size-.5;
    int2 center = int2(floor(f+.5));
    float2 uv = f-center;
    float4 sum=0;
    float weight=0;
    float shade=0;
    [unroll] for(int j=-1;j<=1;j++) [unroll] for(int i=-1;i<=1;i++) {
        int2 pix = clamp(center+int2(i,j),0,int2(size)-1);
        float2 g = info.Load(int3(pix,0));
        float delta = abs(z-g.x)/max(1,min(z,g.x));
        float2 filter = float2(i,j)-uv;
        float k = exp2(-lerp(2.95,1.55,smoothstep(.2,.86,cloud.Load(int3(pix,0)).a))*dot(filter,filter));
        k /= 1+min(delta,1000)*24;
        sum += k*cloud.Load(int3(pix,0));
        shade += k*g.y;
        weight += k;
    }
    sum /= max(weight,1e-6);
    shade /= max(weight,1e-6);
    if (weight<.0001 && z<layer.x*.7) { sum=0; shade=0; }
    if (style.w==1) return float4(sum.aaa,1);
    if (style.w==2) return float4((saturate(log2(max(1,z))/20)).xxx,1);
    if (style.w==3) return float4(shade.xxx,1);
    if (style.w==4) return float4(rayAt(r.uv)*.5+.5,1);
    sum.a += (1-sum.a)*shade;
    // Fill the gap between the stock, unfogged terrain and the sky at the
    // limb. Integrate only the last few kilometres of dense lower atmosphere.
    float3 d = rayAt(r.uv);
    float t = z/max(.01,dot(d,look.xyz));
    float ground = crossings(eye.xyz,d,eye.w).x;
    if (look.w>0 && ground<1e9 && t>ground-eye.w*.15) t=ground;
    if (ground>0) t=min(ground,t);
    // Continue haze above the limb along the tangent to avoid a hard cutoff.
    float closest = max(0,-dot(eye.xyz,d));
    float tangentHeight = max(0,length(eye.xyz+d*closest)-eye.w);
    t = min(t, max(closest, 0));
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
    return sum;
}
