
// Single cumulus study. Test-only coordinates in km from the shared base.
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
    a.xy/=widthKm;
    a.z/=clamp(depthKm/1.63,.20,.96);
    if (abs(a.x)>2.5 || abs(a.y)>2.2 || a.z<-.22 || a.z>2.35) return 0;
    float3 q=a*.16+float3(.24,.87,.61);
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

    // Taper the shared base toward the downwind side. The deeper
    // roots under each crown leave a shallow saddle between them.
    float3 root=b-float3(0,0,.17);
    float flank=smoothstep(-.82,1.62,b.x);
    float mass=cuLobe(root,float3(1.77,1.05-.36*flank,.37-.22*flank));
    mass=max(mass,cuLobe(b-float3(.57,-.23,.21),float3(.58,.63,.38)));
    mass=max(mass,cuLobe(b-float3(-.62,-.11,.22),float3(.53,.71,.39)));
    mass=max(mass,cuLobe(b-float3(1.45,.21,.20),float3(.49,.34,.09)));
    float3 centre=lerp(float3(-.09,.02,.85),float3(-.46,.04,.92),growth);
    mass=max(mass,cuCrown(b-centre,float3(.71,.74,.86),float2(.83,-.56)));
    mass=max(mass,cuCrown(b-float3(.585,-.30,.54+.40*growth),float3(.437,.56,.45+.33*growth),float2(.08,-.997)));
    mass=max(mass,cuCrown(b-float3(-.70,-.39,.56+.50*growth),float3(.42,.38,.42+.21*growth),float2(-.96,.28)));
    mass=max(mass,cuCrown(b-float3(.78,-.18,.50),float3(.54,.54,.52),float2(.89,.46)));
    mass=max(mass,cuCrown(b-float3(-1.09,-.21,.37),float3(.47,.52,.39),float2(.96,-.28)));
    mass=max(mass,cuCrown(b-float3(-.01,-.54,.47),float3(.55,.42,.45),float2(.45,-.89)));
    mass=max(mass,cuCrown(b-float3(-.34,.64,.51),float3(.54,.54,.54),float2(.48,.88)));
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
    return body*foot*lerp(extinction.x,extinction.y,smoothstep(.01,.10,mass));
}


// Approximate diffuse skylight in deep folds while keeping the base
// darker. Height is body-relative and tied to this fixed fixture.
float3 singleCumulusLight(float3 c, float height, float sky, float tau, float day) {
    float rise = smoothstep(950,2050,height);
    float3 indirect = float3(.27,.345,.46)*(.39+.61*rise)*(.78+.22*sky);
    return c*float3(.86,.89,.93)+indirect*(1-exp(-.82*tau))*day;
}
