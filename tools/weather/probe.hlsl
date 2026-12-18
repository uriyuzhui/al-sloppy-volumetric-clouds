// Appended to the production shader by the offline tool. Coordinates
// follow the ERA5 grid with the antimeridian at the edge and north up.
Texture2D<float> regional : register(t10);

float4 WeatherProbe(Raster r) : SV_Target {
    float2 a = (r.uv-.5)*float2(6.28318530718,-3.14159265359);
    float2 s,c;
    sincos(a,s,c);
    float3 n = float3(c.x*c.y,s.y,s.x*c.y);

    // Control from the real RSS distant-deck function, frozen at phase 0.
    Raster tile = (Raster)0;
    tile.uv = float2(n.y>=0 ? .25 : .75,.5)+n.xz*float2(.23,.46)*rsqrt(1+abs(n.y));
    tile.pos.y = tile.uv.y*orbit.w;
    float baseline = BakeWeather(tile).b;

    uint width,height;
    weatherA.GetDimensions(width,height);
    float edge = .5/height;
    float2 uv = float2(r.uv.x,clamp(r.uv.y,edge,1-edge));
    float4 layers = weatherA.SampleLevel(wrapLinear,uv,0);
    float4 state = weatherB.SampleLevel(wrapLinear,uv,0);
    float water = layers.a*layers.a;
    float ice = state.x*state.x;
    float energy = state.y*state.y;
    float2 wind = (state.zw*255-128)*.25;
    float3 east = float3(-s.x,0,c.x);
    float3 drift = east*wind.x+cross(east,n)*wind.y;

    // Approximate overlap between the maximum and random overlap limits.
    float maximum = max(layers.r,max(layers.g,layers.b));
    float randomOverlap = 1-(1-layers.r)*(1-layers.g)*(1-layers.b);
    float fraction = lerp(maximum,randomOverlap,.65);
    float deep = smoothstep(.01,.28,energy)*smoothstep(.015,.22,ice+water)*layers.b;
    float front = layers.g*smoothstep(.20,.85,layers.b)*(1-deep);
    float sheet = smoothstep(.53,.97,layers.r)*(1-front)*(1-deep);

#if ORIGINAL
    // Frozen single-scale comparison for the Atlantic regression crop.
    float3 q = n*16;
    float4 warp = noise3(q*.23);
    q += .16*(warp.bra-.5);
    float4 tuft = noise3(q);
    float street = (noise3(q+.009*drift).r+tuft.r+noise3(q-.009*drift).r)/3;
    float folded = noise3(q*.48+.12*warp.abr).b;
    float cell = lerp(street,tuft.g,deep);
    float detail = lerp(cell-.5,folded-.5,saturate(sheet+front));
    float cover = saturate(fraction+detail*2.4*fraction*(1-fraction));
    // Coarsening suppresses the clear and overcast tails. A small
    // stretch calibrated at one degree compensates for the lost contrast.
    cover = saturate((cover-.04)/.904);
    // Distribute mass inside a coarse cell. Broken banks concentrate
    // condensate into tufts. Decks retain continuous interiors. A small
    // domain warp keeps the fine structure aligned to the larger folds.
    float4 fine = noise3(q*2.1+(tuft.abr-.5)*.16);
    float4 eddy = noise3(q*.67+(warp.bga-.5)*.28);
    float lobes = .55*(street-.5)+.30*(eddy.r-.5)+.15*(fine.g-.5);
    float ridge = .6*(folded-.5)+.4*(fine.b-.5);
    float variation = lerp(lobes,ridge,front);
    float quiet = max(sheet,.8*front);
    float broken = saturate(cover+variation*lerp(6.5,2.2,quiet)*cover*(1-cover));
    float thick = 1-exp(-14*water-7*ice);
    float relief = (fine.r-.5)*.55 + variation*1.5;
    float alpha = broken*lerp(.13,.96,thick)*(1+relief*lerp(1,.48,quiet));
    alpha = max(alpha,min(broken,layers.r)*(.34+.34*sheet));
    alpha = lerp(alpha,max(alpha,.93*broken),deep);
#else
    // Low band comes from the three cover layers. Recover regional
    // structure before adding any procedural breakup.
#if REGIONAL
    uv.y = clamp(r.uv.y,.5*edge,1-.5*edge);
    float correction = regional.SampleLevel(wrapLinear,uv,0) - 128./255;
    fraction = saturate(fraction+correction);
#endif
    // Sample on the sphere. Bend the wind-aligned fibres with an
    // independently rotated field to break the volume's repeat period.
    float3 bend = noise3(n.zxy*2.37).abr-.5;
    float3 q = n*7.31+.25*bend;
    float3 offset = .006*drift;
    float fold = .5*noise3(q).a+.25*(noise3(q-offset).a+noise3(q+offset).a)-.5;
    float3 twisted = float3(dot(q,float3(.36,.48,-.8)),
                            dot(q,float3(-.8,.60,0)),dot(q,float3(.48,.64,.60)));
    float tuft = noise3(1.83*twisted+.21*bend).b-.5;
    float quiet = max(sheet,.8*front);
    float variation = lerp(fold,tuft,.18+.32*deep);
    float edgeWeight = fraction*(1-fraction)*lerp(1,.4,quiet);
    // The extra band restores most of the tails lost by averaging.
#if REGIONAL
    float cover = saturate((fraction-.014)/.968 + .76*variation*edgeWeight);
#else
    float cover = saturate((fraction-.028)/.932 + .76*variation*edgeWeight);
#endif
    // Preserve gaps and soften continuous interiors. Avoid amplifying
    // the same noise a second time when converting cover to opacity.
    float thick = 1-exp(-14*water-7*ice);
    float broken = saturate(cover + .7*tuft*edgeWeight);
    // A continuous lower deck adds extinction even where the water
    // channel quantizes to zero. Hard opacity floors leave flat patches.
    float low = min(broken,layers.r)*(.26+.34*sheet);
    float alpha = lerp(.13*broken + low, .96*broken, thick);
    alpha = lerp(alpha,.95*broken,deep);
    alpha *= 1+(.44*variation+.24*tuft)*lerp(1,.57,quiet);
#endif
    return float4(cover,saturate(alpha),deep,baseline);
}
