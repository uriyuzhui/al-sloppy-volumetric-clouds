// Offline Earth probe. Climate stays fixed to the globe while the two air
// masses and each storm move in their own frames. One draw writes all layers.
struct SystemFrame {
    float4 axis;       // centre direction, inverse angular scale
    float4 along;      // eastward track, strength
    float4 pole;       // towards the local pole, winding angle
};
cbuffer World : register(b1) {
    float4 months;     // atlas slices, seasonal blend, noise window phase
    float4 windowA, windowB; // spatial seed and signed time in Earth radii per m/s
    SystemFrame systems[24];
};

struct WeatherMaps {
    float4 layers : SV_Target0;
    float4 state : SV_Target1;
};

float2 climateUV(float2 uv, float month) {
    return float2(uv.x, (month+clamp(uv.y,.5/120,1-.5/120))/12);
}

float2 rotate2(float2 p, float a) {
    float s,c;
    sincos(a,s,c);
    return float2(c*p.x-s*p.y,s*p.x+c*p.y);
}

// Evaluate the shield and the trailing front in the same curled coordinates.
// The negative lobe opens a dry slot between the head and the broken wake.
float4 frontsAtPoint(float3 n, out float3 gust, out float3 pull) {
    float4 fields = 0;
    gust = 0;
    pull = 0;
    [loop] for (int i=0; i<24; ++i) {
        SystemFrame storm = systems[i];
        // A pressure system covers a wider region than its strongest lift.
        float inv = storm.axis.w*.72;
        float d2 = max(0,2-2*dot(storm.axis.xyz,n))*inv*inv;
        [branch] if (d2<7.84 && storm.along.w>0) {
            float2 local = float2(dot(n,storm.along.xyz),dot(n,storm.pole.xyz))*inv;
            float weight = storm.along.w*(1-smoothstep(4,7.84,d2));
            // Less wound systems stretch along the track. Pull the air
            // into elongated bands around the sloping frontal boundary.
            float closed = smoothstep(2.9,4.6,storm.pole.w)*smoothstep(.42,1.18,storm.along.w);
            float open = 1-closed;
            float2 xy = local*float2(1-.22*open,1+.32*open);
            float twist = (.4*storm.pole.w+1.49*closed)*exp(-.76*dot(xy,xy));
            float2 p = rotate2(xy,-twist);
            float2 delta = (rotate2(xy,-twist*min(1,weight)*.67)-xy)/inv;
            delta += weight*open*exp(-.44*d2)*float2(-.46*local.x+.38*local.y,.30*local.y)/inv;
            pull += delta.x*storm.along.xyz+delta.y*storm.pole.xyz;
            float lineX = p.x-.38+.30*p.y*p.y-.34*open*p.y;
            float tail = exp(-lineX*lineX*14)*smoothstep(-2.55,-.7,p.y)*(1-smoothstep(.15,.75,p.y));
            float2 head = (p-float2(.24,.47))*float2(1.05,2.2);
            float shield = exp(-dot(head,head));
            float2 slot = (p+float2(.24,.28))*float2(2.6,1.25);
            float dry = exp(-dot(slot,slot));
            float wake = exp(-2*dot(p+float2(1,.6),p+float2(1,.6)));
            fields += weight*float4(shield,tail,dry,wake)*.81;
            gust += weight*exp(-.68*d2)*(-xy.y*storm.along.xyz+xy.x*storm.pole.xyz)*(9+7*closed);
        }
    }
    return fields;
}

// Fixed orthonormal basis for sampling independent octaves.
float3 cellBasis(float3 v) {
    return float3(dot(v,float3(.36,.48,-.8)),dot(v,float3(-.8,.60,0)),
                  dot(v,float3(.48,.64,.60)));
}

float3 spin(float3 v,float4 rot) {
    return v+2*cross(rot.xyz,cross(rot.xyz,v)+rot.w*v);
}

// Low-frequency anomalies have a longer reach than the wind-aligned
// regional bands. Both use the same signed travel time and spatial seed.
float4 air(float3 n, float3 pull, float3 lower, float3 upper, float3 regime, float4 window, out float plume) {
    float3 origin = window.xyz;
    float3 high = normalize(n+pull-window.w*upper);
    float3 low = normalize(n+.37*pull-window.w*lower);
    float3 bend = noise3(high*1.72+origin.zxy).abr-.5;
    // Backtrace the shared band between the two air masses. Two rotations
    // about perpendicular axes bend a bank without a longitude seam.
    // Their axes and phases stay fixed throughout this seed window.
    float zone = smoothstep(.17,.43,abs(n.y))*(1-smoothstep(.7,.96,abs(n.y)));
    float3 path = normalize(n+.68*pull-window.w*(lower+.46*(upper-lower)));
    float4 windBend = noise3(path*float3(.46,.35,.46)+origin.zyx)-.5;
    float2 u;
    sincos(6.283185*origin.x,u.x,u.y);
    float2 p = float2(dot(u,path.xz),dot(float2(-u.y,u.x),path.xz));
    float2 a = rotate2(float2(p.y,path.y),.25*sin(4.74*p.x+origin.y*6.283185));
    float2 b = rotate2(float2(p.x,a.y),.20*sin(5.21*a.x+origin.z*6.283185));
    float3 ribbon = float3(b.x,b.y+.012*bend.x+.54*windBend.b+.024*windBend.a,a.x);

    float3 q = high+.126*bend;
    float4 syn = noise3(q*1.51+origin)-.5;
    // Stretch the upper moisture field along parallels, with the same
    // bending and motion as the regional folds. Avoid a longitude seam.
    float3 outflow = (high+.081*bend)*float3(1.69,2.50,1.69)+origin;
    float4 moisture = noise3(outflow)-.5;
    plume = .78*moisture.b+.57*moisture.a;
    // Upper and lower air stretch by different amounts along the flow.
    float3 bank = cellBasis(low*float3(2.34,2.67,2.34)+.21*bend)+origin.yzx;
    float4 sheet = noise3(bank)-.5;
    float3 regional = q.zxy*float3(5.6,5.6,6.6)+origin+.29*syn.abr;
    float folds = noise3(regional).a-.5;
    float fine = noise3(cellBasis(regional.yzx)*2.83+.32*bend).a-.5;

    // Vary lattice orientation and spacing per seed window. The unit
    // quaternion stays fixed as the air moves.
    float3 scale = float3(9.1,9.65,9.1);
    float2 ss,cc;
    sincos(6.28318530718*origin.yz,ss,cc);
    float4 rot = float4(sqrt(1-origin.x)*float2(ss.x,cc.x),sqrt(origin.x)*float2(ss.y,cc.y));
    scale *= .72+.55*origin.z;
    float3 cells = spin((low+.051*bend)*scale+origin+.36*sheet.abr,rot);
    float tuft = noise3(cells).b-.5;
    float3 broken = cellBasis(cells.yzx*1.56)+.26*syn.gba;
    float3 gaps = cellBasis(broken.zxy)*1.51+.24*sheet.bra;
    float pockets = .54*tuft+.79*(noise3(broken).a-.5)+.33*(noise3(gaps).a-.5);

    // Let fine filaments drift relative to the main bank as the upper
    // and lower trajectories separate. The smaller cells can still break
    // away from a coherent current in otherwise disorganized air.
    float4 freeAir = float4(syn.b, sheet.a, .99*folds+.27*fine, pockets);
    float4 band = noise3(ribbon*float3(.94,3.15,.94)+origin+.13*bend)-.5;
    float3 filament = ribbon+.055*windBend.aar+.14*(high-low);
    float4 thin = noise3(cellBasis(filament*float3(1.63,8.5,1.63))+.19*syn.abr+origin.zxy)-.5;
    float4 streak = float4(.82*band.b,.85*band.a,.85*thin.b,.82*thin.a);

    float organized = smoothstep(-.14,.13,windBend.a+.34*syn.g);
    float broad = .18+.32*organized+.27*regime.x;
    float bankFlow = .32+.25*organized+.25*regime.z+.06*regime.y;
    float regionalFlow = .40+.24*organized+.27*regime.y;
    float small = .36+.22*organized+.19*regime.z;
    float4 w = zone*float4(broad,bankFlow,regionalFlow,small);
    return lerp(freeAir,streak,w)*rsqrt(w*w+(1-w)*(1-w));
}

WeatherMaps WeatherProbe(Raster r) {
    float2 a = (r.uv-.5)*float2(6.28318530718,-3.14159265359);
    float2 s,c;
    sincos(a,s,c);
    float3 n = float3(c.x*c.y,s.y,s.x*c.y);
    float3 east = float3(-s.x,0,c.x);
    float3 north = cross(east,n);
    float2 uv0 = climateUV(r.uv,months.x);
    float2 uv1 = climateUV(r.uv,months.y);
    float4 normal = lerp(weatherA.SampleLevel(wrapLinear,uv0,0),weatherA.SampleLevel(wrapLinear,uv1,0),months.z);
    float4 wind = lerp(weatherB.SampleLevel(wrapLinear,uv0,0),weatherB.SampleLevel(wrapLinear,uv1,0),months.z);
    // Fade unresolved polar variations to a common value around each pole.
    float polar = smoothstep(0,.045,c.y);
    wind = (wind*255-128)*float4(16,16,40,40)/127*polar;
    float3 lower = east*wind.x+north*wind.y;
    float3 upper = east*wind.z+north*wind.w;
    float3 gust,pull;
    float4 front = frontsAtPoint(n,gust,pull);
    float plumeA,plumeB;
    // The interpolated monthly atlas controls broad organization,
    // differential advection and the likelihood of a persistent deck.
    float jet = smoothstep(4,21,length(upper));
    float shear = smoothstep(3,16,length(upper-lower));
    float deckClimate = smoothstep(.36,.71,normal.x)*(1-smoothstep(.04,.23,normal.z));
    float3 regime = float3(jet,shear,deckClimate);
    float4 x = air(n,pull,lower,upper,regime,windowA,plumeA);
    float4 y = air(n,pull,lower,upper,regime,windowB,plumeB);
    // Constant variance through each change of seed.
    float2 blend = float2(1-months.w,months.w);
    blend = normalize(blend);
    float4 weather = x*blend.x+y*blend.y;
    float shield = front.x;
    float tail = front.y;
    float dry = front.z;
    float wake = front.w;
    float moist = smoothstep(.27,.75,normal.y);
    float rain = smoothstep(.033,.333,normal.z);
    float stable = (1-smoothstep(.28,.63,normal.a))*(1-rain);
    float storm = saturate(shield+.91*tail);
    float regional = weather.z*(1.02+.42*storm)+weather.w*(.64-.17*stable+.35*wake);
    float anomaly = 1.85*weather.x+1.32*weather.y+regional;
    float chance = clamp(normal.x,.01,.99);
    float threshold = .291*log(chance/(1-chance));
    // Broad lift over dry continental air should leave larger clear
    // sectors than the same forcing over a moist storm track.
    float available = .51+.49*smoothstep(.31,.69,chance);
    float wet = threshold+anomaly+available*(.79*shield+.70*tail)-.87*dry-.28*wake;
    // Leave a longer tail of scattered low cloud below the transition
    // to connected decks. Preserve the exact clear and overcast endpoints.
    float total = smoothstep(-.70,.68,wet);
    float bias = .29-.46*smoothstep(.1,.4,total)+.66*smoothstep(.59,.90,total);
    total += bias*total*(1-total);

    // Partition total coverage between overlapping layers. A low deck
    // favours dry, stable air. Deep moist ascent supplies an upper veil.
    float deep = moist*rain*smoothstep(-.07,.5,weather.x+weather.w+.38*storm+.22*wet);
    float high = saturate(.26+.53*moist+.5*storm+.39*deep+weather.x*1.6-weather.y-.6*dry);
    float low = saturate(.88+.35*stable-.63*moist+.36*deep+.32*wake+weather.y*1.68-.45*weather.x);
    float mid = saturate(.08+.35*rain+.82*storm+.48*deep+weather.z+.22*wet);
    float3 layers = float3(low,mid,high);
    layers /= max(.01,max(max(low,mid),high));
    // Invert the same maximum/random mixture used in the map probe.
    float amplitude = total;
    [unroll] for (int j=0;j<3;j++) {
        float3 clear = 1-amplitude*layers;
        float estimated = .35*amplitude+.65*(1-clear.x*clear.y*clear.z);
        float slope = .35+.65*dot(layers,clear.yzx*clear.zxy);
        amplitude = saturate(amplitude+(total-estimated)/slope);
    }
    layers *= amplitude;
    // In the tropics the cloud shield can extend far past its updrafts.
    // Allow thin trade cloud below clear upper air, and upper cloud over
    // clear low air. Each layer has its own support and degree of breakup.
    float tropics = 1-smoothstep(.29,.55,abs(n.y));
    float plume = plumeA*blend.x+plumeB*blend.y;
    float marine = (1-rain)*smoothstep(.33,.79,chance);
    float lift = .97*weather.x+.87*weather.z+.23*weather.w;
    float supply = .58*chance+.22*normal.y+.29*normal.z-.101;
    // Interior can saturate while strands of thinner ice detach into
    // adjacent air. Use the regional folds to break up the outer edge.
    float iceSupply = supply-.495+1.13*plume+.14*lift+.18*weather.z;
    float veil = smoothstep(-.19,.18,iceSupply);
    veil += (1-veil)*.28*smoothstep(.04,.52,iceSupply*.41+.30*plume+weather.z+.23*rain);
    float core = smoothstep(.04,.53,lift+.19*plume+.23*rain-.10);
    float middle = smoothstep(.055,.75,.246*chance+.082*rain+.37*lift+.194*core);
    // Stable marine air favours connected banks over isolated pockets.
    float breakup = (.73-.30*marine)*weather.w;
    float deck = smoothstep(-.085,1.02,.21*chance+.335*marine+.074+.45*weather.y+breakup-.067*veil);
    deck *= smoothstep(.085,.38,chance);
    deck = lerp(deck,smoothstep(.05,.74,deck),marine);
    float3 tropical = float3(deck,middle,veil);
    layers = lerp(layers,tropical,tropics);
    // Keep the strongest layer distinct where the two regimes meet.
    float peak = max(layers.r,max(layers.g,layers.b));
    layers = saturate(layers*(1+1.34*tropics*(1-tropics)*smoothstep(.28,.75,peak)));
    deep = lerp(deep,core*rain*moist,tropics);
    float liquid = (.033+.098*layers.x+.24*storm+.39*deep)*(layers.x+.42*layers.y);
    float ice = (.019+.16*layers.y+.35*deep)*layers.z;
    float energy = moist*(.042*rain+.58*deep)*saturate(.52+weather.w);
    float2 flow = wind.xy+float2(dot(gust,east),dot(gust,north));
    WeatherMaps result;
    result.layers = float4(layers,sqrt(saturate(liquid)));
    result.state = float4(sqrt(saturate(float2(ice,energy))), (flow*4+128)/255);
    return result;
}
