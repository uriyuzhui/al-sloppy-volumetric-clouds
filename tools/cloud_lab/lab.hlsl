// All spatial controls use local cloud coordinates. Built-in transformations
// apply in each primitive's unit sphere, after the game's branching math.
struct Lobe { float4 position; float4 radius; };
cbuffer Lab : register(b0) {
    float4 camera;  // yaw, pitch, span, steps
    float4 light;   // azimuth, altitude, extinction, shadow strength
    float4 traits;  // vigor, width, branch, vertical scale
    float4 randoms; // rnd.xyz, noise scale
    float4 detail;  // warp, folds, fine, edge
    float4 phase;   // offset.xyz, slice
    float4 debug;   // view, active slots, selected, solo
    float4 frame;   // sunlight probes, reserved, pan xy
    Lobe lobes[12];
};
RWTexture2D<float4> outputImage : register(u0);

void adjust(inout float3 p,int i) {
    Lobe l=lobes[i];
    float2 cs=float2(cos(radians(l.radius.w)),sin(radians(l.radius.w)));
    p-=l.position.xyz;
    p.xy=float2(dot(p.xy,cs),dot(p.xy,float2(-cs.y,cs.x)));
    p/=l.radius.xyz;
    if(l.position.w==0 || (debug.w>0 && i!=debug.z)) p=100;
}
void extend(float3 a,inout float mass,out int owner,float3 h,float3 arm,float3 tip,float3 bud) {
    float4 d=float4(dot(h,h),dot(arm,arm),dot(tip,tip),dot(bud,bud));
    float best=min(min(d.x,d.y),min(d.z,d.w));
    owner=best==d.x?0:best==d.y?1:best==d.z?2:3;
    [loop] for(int i=4;i<(int)debug.y;i++) {
        float3 p=a;
        adjust(p,i);
        float m=1-length(p);
        if(m>mass) { owner=i; mass=m; }
    }
}

float density(float3 p,out int owner) {
    owner=-1;
    float t=p.z/traits.w, z=t, border=0;
    if(t<0 || t>1.13 || any(abs(p.xy)>2.5)) return 0;
    float2 xy=p.xy;
    float3 rnd=randoms.xyz;
    float vigor=traits.x,width=traits.y;
    float4 pick=float4(0,0,traits.z/21.7,0);
    float4 cumulusNoise=float4(randoms.w/.093,detail.w,1,1);
    float3 low=p*16900*.093/1.28, offset=phase.xyz/1.28;
    float4 style=1;
    float warp=detail.x,folds=detail.y,fine=detail.z,cone=0;
    /* replay */
}
float3 direction(float2 angles) {
    float2 a=radians(angles);
    return float3(sin(a.x)*cos(a.y),-cos(a.x)*cos(a.y),sin(a.y));
}
[numthreads(8,8,1)]
void render(uint3 id:SV_DispatchThreadID) {
    uint width,height;
    outputImage.GetDimensions(width,height);
    if(any(id.xy>=uint2(width,height))) return;
    float2 uv=(float2(id.xy)+.5-float2(width,height)*.5)/height;
    uv.y=-uv.y;
    float2 screen=uv*camera.z+frame.zw;
    float3 eye=direction(camera.xy),sun=direction(light.xy);
    float3 right=direction(float2(camera.x+90,0));
    float3 origin=float3(0,0,.52*traits.w)+screen.x*right+screen.y*cross(eye,right);
    int mode=(int)debug.x;
    float3 bg=lerp(float3(.64,.8,.93),float3(.12,.37,.68),saturate(.52+uv.y));
    float3 col=0;
    float trans=1;
    // Restrict the march to the fixture bounds, especially for top views.
    float3 inv=1/(eye+1e-7);
    float3 u=(float3(-2.5,-2.5,0)-origin)*inv;
    float3 v=(float3(2.5,2.5,1.13*traits.w)-origin)*inv;
    float3 lo=min(u,v),hi=max(u,v);
    float nearT=min(hi.x,min(hi.y,hi.z));
    float farT=max(lo.x,max(lo.y,lo.z));
    float stepSize=max(0,nearT-farT)/camera.w;
    float noise=frac(blueNoise.Load(int3(id.xy & 63u,0)).y);
    float jitter=cameraPhase(nearT,stepSize,noise);
    [loop] for(int i=0;i<(int)camera.w;i++) {
        float3 p=origin+eye*(nearT-(i+jitter)*stepSize);
        if(mode==3) p=origin+eye*phase.w;
        int owner;
        float d=density(p,owner);
        if(mode==3) {
            float v=saturate(d/3);
            col=float3(v,smoothstep(.1,.85,v),.16+.46*v);
            break;
        }
        if(d<=0) continue;
        float alpha=1-exp(-light.z*d*stepSize);
        float3 color=1;
        if(mode==2) {
            color=.55+.43*cos(2.4*owner+float3(0,2,4));
            if(owner==debug.z) color=float3(1,.83,.23);
        }
        if(mode==0 || mode==4) {
            float shadow=0;
            // Resample the original eight-probe curve over the same light path.
            // Scale each weight by the interval so more probes preserve opacity.
            int probes=(int)frame.x;
            float stride=8.0/probes;
            [loop] for(int j=0;j<probes;j++) {
                int unused;
                float u=(j+.5)*stride-.5;
                float dist=.025+u*(.033+u*.011);
                shadow+=density(p+sun*dist,unused)*(.033+.022*u)*stride;
            }
            float direct=exp(-light.w*shadow);
            color=mode==4 ? direct.xxx : float3(.38,.48,.62)*(.53+.47*saturate(p.z/traits.w))
                +float3(.66,.59,.49)*direct;
        }
        col+=trans*alpha*color;
        trans*=1-alpha;
        if(trans<CAMERA_CUTOFF) break;
    }
    if(mode==0) col+=trans*bg;
    outputImage[id.xy]=float4(col.bgr,1);
}
