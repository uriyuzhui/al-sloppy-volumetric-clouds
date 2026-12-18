// Offline adapter for ASVC's flight density and shadow samples. The inputs
// describe a neighbourhood. They are never sampled as cloud opacity.
Texture2D<float> regional : register(t10);
Texture2D<float4> neighbourhood : register(t11);

float4 conditions(float3 n) {
    float2 uv = float2(.5+atan2(n.z,n.x)/6.28318530718, .5-asin(clamp(n.y,-1,1))/3.14159265);
    float2 baseUV = float2(uv.x, clamp(uv.y,.5/180,1-.5/180));
    float4 layers = weatherA.SampleLevel(wrapLinear,baseUV,0);
    float4 state = weatherB.SampleLevel(wrapLinear,baseUV,0);
    uv.y = clamp(uv.y,.5/360,1-.5/360);
    float correction = regional.SampleLevel(wrapLinear,uv,0)-128./255;
    // The combined correction has no altitude. Share by layer occupancy,
    // leaving clear lower air clear below a high veil.
    float share = rcp(max(.1,layers.r+layers.g+layers.b));
    float low = saturate(layers.r*(1+correction*share));
    float mid = saturate(layers.g*(1+correction*share));
    float liquid = layers.w*layers.w;
    float energy = state.y*state.y;
    float lift = smoothstep(.015,.24,energy)*smoothstep(.008,.16,liquid+state.x*state.x);
    float stable = smoothstep(.30,.91,low+.27*mid)*(1-.87*lift);

    // World-space clusters and streets, stretched along the surface wind.
    // Keep their phase independent of humidity, camera and output resolution.
    float3 east = cross(n,float3(0,1,0));
    east *= rsqrt(max(1e-5,dot(east,east)));
    float2 wind = (state.zw*255-128)*.25;
    float3 drift = wind.x*east + wind.y*cross(east,n);
    float3 q = n*(eye.w/83000);
    float3 bend = noise3(q.yzx*.39).abr-.5;
    q += .19*bend;
    float3 span = .012*drift;
    float bank = .5*noise3(q).a+.25*(noise3(q+span).a+noise3(q-span).a)-.5;
    float3 cells = q.zxy*2.31+.14*bend;
    float4 parcel = noise3(cells);
    float pockets = parcel.b-.5;
    float broken = low*(1-low);
    float supply = low+broken*(1.75*bank+.68*pockets);
    float cover = smoothstep(.012,.16,low)*saturate(.13+.62*supply+.18*stable);
    float base = .07-.14*stable+.056*bank-.06*lift;
    // Gentle variation in condensation height across connected decks.
    // Keep the smaller rolls in body space, independent of map texels.
    float4 rolls = noise3(q.yzx*6.71+.35*bend);
    float undulation = .65*(rolls.r-.5)+.35*(rolls.a-.5);
    base += stable*(.14*undulation+.064*pockets);
    // Alternate between connected tops with scalloped seams and open
    // pockets with cloud concentrated along their irregular rims.
    float3 curved = cells+.074*(rolls.abr-.5);
    float cell = .72*noise3(curved).g+.28*noise3(curved.yzx*1.73).g;
    float closed = smoothstep(.54,.88,low+.16*bank-.18*lift);
    float pillow = smoothstep(.27,.78,cell);
    float rim = smoothstep(.23,.44,cell)*(1-smoothstep(.46,.67,cell));
    float pattern = lerp(rim-.52,pillow-.41,closed);
    float marine = smoothstep(.10,.44,low)*(1-lift);
    // Surface wind organizes broken banks into streets. Average samples
    // along the wind instead of scrolling an axis-aligned stripe texture.
    float3 along = drift.zxy*.023;
    float street = (.25*noise3(cells-along).a+.5*parcel.a+.25*noise3(cells+along).a)-.5;
    float lined = smoothstep(3,12,length(drift))*(1-closed);
    float structure = lerp(pattern,street*2,lined);
    cover += marine*lerp(.34,.16,closed)*structure;
    base += marine*(.066*structure+.038*undulation);
    stable *= 1-.25*marine*smoothstep(.39,.86,cell);
    // Group active towers around shared updrafts with drier flanks.
    float plume = smoothstep(.26,.78,parcel.r+.33*bank);
    cover += lift*smoothstep(.08,.41,low)*(.32*plume-.12);
    base -= .072*lift*plume;
    stable *= .74+.23*smoothstep(.18,.84,rolls.b);
    float upper = .44+.38*mid+.05*bank;
    return float4(saturate(cover),stable,base,upper);
}

// Reuse directions in the unused history slots of the offline probe.
// A tangent-plane cache can be sampled by both the camera and light rays.
float4 LocalBake(Raster r) : SV_Target {
    float2 offset = (r.uv-.5)*(65536/eye.w);
    return conditions(normalize(oldLook.xyz+oldDx.xyz*offset.x+oldDy.xyz*offset.y));
}

float4 localWeather(float3 n) {
    [branch] if (orbit.z>0) {
        float z = dot(n,oldLook.xyz);
        float2 uv = float2(dot(n,oldDx.xyz),dot(n,oldDy.xyz))*(eye.w/65536)/max(.01,z);
        float edge = max(abs(uv.x),abs(uv.y));
        [branch] if (z>0 && edge<.498) {
            float4 w = neighbourhood.SampleLevel(wrapLinear,uv+.5,0);
            [branch] if (edge<.46) return w;
            return lerp(w,conditions(n),smoothstep(.46,.498,edge));
        }
    }
    return conditions(n);
}

// Use the production march, sunlight and spatial resolve with a uniform
// ocean behind them. No scene geometry or temporal reconstruction.
Result WeatherProbe(Raster r) {
    return Volume(r);
}

float4 LocalResolve(Raster r) : SV_Target {
    float4 lit = Resolve(r);
    return float4(lit.rgb+(1-lit.a)*float3(.093,.217,.32),lit.a);
}
