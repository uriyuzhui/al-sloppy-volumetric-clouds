
// Single cumulus study. Test-only coordinates in km from the shared base.
// One immutable set per cloud, shared by camera, light and shadow rays.
cbuffer Thermal : register(b3) {
    float4 cuPhase;       // noise offset, vertical scale
    float4 cuBasis;       // inverse horizontal rotation and scale
    float4 cuSkirt;       // length, width, thickness, taper
    float4 cuTail;        // position xy, length, thickness
    float4 cuCentres[7];  // xyz and branch axis x
    float4 cuRadii[7];    // xyz and branch axis y
    float4 cuState;       // active crowns, extinction, base curvature, asymmetry
};
// The parent defines an updraft, the two smaller lobes grow on its upper
// surface. Rotating the shoulder axis changes the silhouette in depth.
float cuLobe(float3 a, float3 radius) {
    return (1-length(a/radius))*min(radius.x,min(radius.y,radius.z));
}
float cuCrown(float3 a, float3 radius, float2 axis) {
    float3 b=a/radius;
    float3 tip=b-float3(.32*axis,.71);
    float3 bud=b-float3(-.63*axis,.53);
    float core=1-length(b);
    core=max(core,.56-length(tip*float3(.87,.89,1.31)));
    core=max(core,.42-length(bud*float3(.93,.96,1.10)));
    return core*min(radius.x,min(radius.y,radius.z));
}

float singleCumulus(float3 p, float depthKm, float fine, float cone) {
    // Edge strength controls the width and opacity of the rim and its
    // fine erosion. Leave the updrafts, broad folds and lighting alone.
    float edgeStrength = ASVC_CU_EDGE;
    float3 a=float3(p.z,p.y-3550,length(p)-eye.w-900)*.001;
    // Uniform fixture at lon/lat zero. Its two synthetic winds represent
    // base and crown. The annual upper wind is much higher than this.
    float4 velocity=replayFlow0.SampleLevel(wrapLinear,float2(.5,.5),0)-.5;
    float2 wind=velocity.rg*64;
    float2 shear=velocity.ba*120-wind;
    float speed=length(wind), delta=length(shear);
    float2 axis=wind/max(speed,1);
    float stretch=1+.14*smoothstep(3,18,speed);
    float rise=saturate(a.z/max(depthKm,.2));
    a.xy-=shear/max(delta,1)*(.27*depthKm*smoothstep(.6,6,delta)*rise*rise);
    // Inverse stretch, compensating across the wind to preserve volume.
    a.xy=a.xy*stretch+axis*dot(axis,a.xy)*(rcp(stretch)-stretch);
    // Small thermals spread out before they build a second crown.
    float growth=smoothstep(.83,1.45,depthKm);
    float widthKm=.49+.51*growth;
    a.xy=float2(dot(a.xy,cuBasis.xy),dot(a.xy,cuBasis.zw))/widthKm;
    a.z/=clamp(depthKm/1.63,.20,.96)*cuPhase.w;
    if (abs(a.x)>2.5 || abs(a.y)>2.2 || a.z<-.22 || a.z>2.35) return 0;
    float3 q=a*.16+cuPhase.xyz;
    float4 c=noise3(q);
    float4 m=noise3(q*2.61+.043*c.bra);
    float3 b=a+.155*(c.bra-.5)+.055*(m.rga-.5);
    // Spread the roots in depth, then draw the upper lobes in. Keep
    // these axes body-fixed as the viewer moves around the cloud.
    float slope=lerp(.83,.67,smoothstep(-.65,.55,b.y));
    b.y*=lerp(slope,1.18,smoothstep(.22,1.84,a.z));
    b.x*=1+.54*(1-growth)*smoothstep(.22,1.6,a.z);
    // Keep a shoulder beyond the crown even when viewed end-on.
    b.xy*=1+float2(.19,.29)*lerp(.55,1,growth)*smoothstep(.38,1.53,a.z);

    // Shallow updrafts spread out. A solitary tall updraft instead
    // carries its base with it and feeds two unequal rising shoulders.
    float3 lead=lerp(float3(-.09,.02,.85),cuCentres[0].xyz,growth);
    lead.xy+=cuCentres[0].xy*(1-growth)*.84*step(.01,abs(cuState.z));
    float simple=1-smoothstep(1,4,cuState.x);
    float3 footPos=b;
    footPos.xy-=lead.xy*simple*(cuState.x<2 ? .51 : .22);
    footPos.x*=1+simple*lerp(.04,.24,growth);
    footPos.y-=cuState.z*(min(1.5,footPos.x*footPos.x)-.30);
    footPos.y*=1+.16*simple;
    float3 root=footPos-float3(0,0,.17);
    float flank=smoothstep(-.82,1.62,footPos.x);
    float mass=cuLobe(root,cuSkirt.xyz-float3(0,.36,.22)*cuSkirt.w*flank);
    float left=simple*(.20-cuState.w*1.05), right=simple*(.20+cuState.w*1.05);
    mass=max(mass,cuLobe(footPos-float3(.57,-.23,.21+right),float3(.58,.63,.38+right)));
    mass=max(mass,cuLobe(footPos-float3(-.62,-.11,.22+left),float3(.53,.71,.39+left)));
    mass=max(mass,cuLobe(footPos-float3(cuTail.xy,.20),float3(cuTail.z,.34,cuTail.w)));
    [loop] for (int i=0;i<(int)cuState.x;i++) {
        float3 centre=cuCentres[i].xyz, radius=cuRadii[i].xyz;
        if (i==0) centre=lead;
        if (i==1 || i==2) {
            centre.z=lerp(i==1?.54:.56,centre.z,growth);
            radius.z=lerp(i==1?.45:.42,radius.z,growth);
        }
        mass=max(mass,cuCrown(b-centre,radius,float2(cuCentres[i].w,cuRadii[i].w)));
    }
    if (cuState.x>=5)
        mass=max(mass,cuLobe(b-float3(.16,.91,.22),float3(.58,.43,.22)));
    if (mass<-.24) return 0;

    // Break up the rim, keeping dense interiors coherent and the base level.
    float4 lobes=noise3(q*4.8+.057*m.gbr);
    mass+=.115*(m.g-.48)+.065*(m.r-.50)+.083*(lobes.g-.47)+.052*(lobes.r-.5);
    float base=.15*(c.a-.5)+.11*(m.r-.5)+.022*(lobes.a-.5);
    base+=.075*smoothstep(.94,1.6,abs(a.x))+.085*exp(-7*dot(a.xy,a.xy));
    float rising=smoothstep(.16,.79,a.z);
    [branch] if (fine>0 && abs(mass)<.16) {
        float4 skin=noise3(q*lerp(13.1,14.7,edgeStrength)+lerp(.09,.064,edgeStrength)*lobes.gbr);
        float4 fringe=noise3(q*lerp(39.7,48.2,edgeStrength)+lerp(.16,.11,edgeStrength)*skin.bra);
        float3 gain=lerp(float3(.052,.032,.027),float3(.057,.025,.024),edgeStrength);
        float folds=dot(gain,float3(skin.g-.47,skin.r-.48,fringe.g-.5));
        float erosion=lerp(-folds,folds,rising);
        mass+=fine*(erosion-.009)*(1-smoothstep(.06,.16,abs(mass)));
    }
    float2 ramp=lerp(float2(.022,.009),float2(.015,.005),edgeStrength);
    float width=max(lerp(ramp.x,ramp.y,rising),cone*2);
    float foot=smoothstep(base-.026,base+.085,a.z);
    float body=smoothstep(-width,width,mass);
    float2 extinction=lerp(float2(1.76,2.65),float2(3.20,2.28),edgeStrength);
    // Attenuate the light and view paths together. Thin edges inherit
    // their colour from the background and scattered light.
    return cuState.y*body*foot*lerp(extinction.x,extinction.y,smoothstep(.01,.10,mass));
}


// Approximate diffuse skylight in deep folds while keeping the base
// darker. Height is body-relative and tied to this fixed fixture.
float3 singleCumulusLight(float3 c, float height, float sky, float tau, float day) {
    float rise = smoothstep(950,2050,height);
    float3 indirect = float3(.27,.345,.46)*(.39+.61*rise)*(.78+.22*sky);
    return c*float3(.86,.89,.93)+indirect*(1-exp(-.82*tau))*day;
}
