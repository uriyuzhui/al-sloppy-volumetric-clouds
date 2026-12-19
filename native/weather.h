// CPU side of the experimental Earth weather provider. No Unity or D3D calls.
#pragma once
#include <stdint.h>
#include <math.h>

namespace asvc_weather {
constexpr double day=86400, year=365.2425*day, radius=6371000, pi=3.141592653589793;
constexpr int width=240, height=120, monthBytes=width*height*4, atlasBytes=24*monthBytes;
constexpr int strips=4, interval=60;
struct Frame {
    float months[4], air[2][4], storms[24][3][4];
};
static_assert(sizeof(Frame)==1200, "World constant buffer layout");

// A distinct SplitMix64 stream for each potential birth and air window.
struct Stream {
    uint64_t counter;
    Stream(uint64_t seed,int64_t epoch,int channel)
        : counter((uint64_t(epoch)*8+channel)^(seed*0xd1342543de82ef95ULL)) {}
    double uniform(double low=0,double high=1) {
        uint64_t x=(counter+=0x9e3779b97f4a7c15ULL);
        x=(x^(x>>30))*0xbf58476d1ce4e5b9ULL;
        x=(x^(x>>27))*0x94d049bb133111ebULL;
        return low+(high-low)*double((x^(x>>31))>>11)*(1./9007199254740992.);
    }
};

struct Season {
    int a,b;
    double t;
    explicit Season(double seconds) {
        constexpr double centres[]={15.5,45.5,75.5,106,136.5,167,197.5,228.5,259,289.5,320,350.5};
        double years=seconds/year;
        double d=(years-floor(years))*366;
        int i=0;
        while (i<12 && centres[i]<=d) ++i;
        a=(i+11)%12;
        b=i%12;
        double start=centres[a]-(i==0 ? 366 : 0);
        t=(d-start)/(centres[b]+(i==12 ? 366 : 0)-start);
    }
    double wind(const uint8_t* component) const {
        return ((1-t)*component[a*monthBytes]+t*component[b*monthBytes]-128)*(40./127);
    }
};

inline bool valid(double ut) {
    // Bound conversions to signed ticks and retain sub-second precision.
    return isfinite(ut) && fabs(ut)<1e15;
}

inline bool evaluate(Frame& f,const uint8_t* atlas,int bytes,double ut,uint64_t seed) {
    if (!atlas || bytes!=atlasBytes || !valid(ut)) return false;
    f=Frame{};
    constexpr double slot=day/2, window=3*slot;
    int64_t epoch=int64_t(floor(ut/window));
    double elapsed=ut-epoch*window;
    Season season(ut);
    f.months[0]=float(season.a);
    f.months[1]=float(season.b);
    f.months[2]=float(season.t);
    f.months[3]=float(elapsed/window);
    for (int i=0;i<2;i++) {
        Stream rng(seed,epoch+i,4);
        for (int j=0;j<3;j++) f.air[i][j]=float(rng.uniform());
        f.air[i][3]=float((elapsed-i*window)/radius);
    }

    int64_t latest=int64_t(floor(ut/slot));
    int count=0;
    for (int64_t birth=latest-5;birth<=latest;birth++) for (int i=0;i<4;i++) {
        Stream rng(seed,birth,i);
        double start=(birth+rng.uniform())*slot;
        double phase=(ut-start)/(rng.uniform(1.4,2.5)*day);
        if (phase<=0 || phase>=1) continue;
        int sign=i%2 ? 1 : -1;
        double lon=rng.uniform(-180,180);
        double lat=sign*rng.uniform(31,56);
        int row=int((90-lat)/1.5), col=int((lon+180)/1.5);
        const uint8_t* upper=atlas+12*monthBytes+(row*width+col)*4+2;
        Season origin(start);
        double u=origin.wind(upper);
        double speed=fmin(20,fmax(4,.62*u+3));
        double gain=fmin(1,fmax(.22,(u+6)/19));
        double drift=sign*rng.uniform(.8,4)+.35*origin.wind(upper+1);
        double north=lat*(pi/180)+drift*(ut-start)/radius;
        double east=lon*(pi/180)+speed*(ut-start)/(radius*cos(.5*(lat*(pi/180)+north)));
        double s=sin(east), c=cos(east), y=sin(north), h=cos(north);
        double tilt=rng.uniform(-.47,.47);
        double tangent[]={-s,0,c}, pole[]={-sign*c*y,sign*h,-sign*s*y};
        auto& storm=f.storms[count++];
        storm[0][0]=float(c*h); storm[0][1]=float(y); storm[0][2]=float(s*h);
        for (int j=0;j<3;j++) {
            storm[1][j]=float(cos(tilt)*tangent[j]+sin(tilt)*pole[j]);
            storm[2][j]=float(cos(tilt)*pole[j]-sin(tilt)*tangent[j]);
        }
        double pulse=sin(pi*phase);
        storm[1][3]=float(pulse*pulse*gain*rng.uniform(.8,1.48));
        storm[0][3]=float(radius/(rng.uniform(670000,1340000)*(.86+.34*phase)));
        storm[2][3]=float((.17+.96*rng.uniform())*(1.25+3.8*phase));
    }
    return true;
}

// Run on one render thread. A generation changes when the body, atlas,
// seed or shader changes. Commit a copy of the schedule only after D3D
// accepts the draw. Discard the copy if the command list fails.
struct Schedule {
    struct Slot {
        int64_t tick=0;
        int completed=0;
    } slots[3];
    static constexpr int preview=3;
    struct Step {
        int write=-1, strip=0;
        int first=-1, second=-1;
        double time=0;
        float blend=0;
        bool reset=false;
    };
    uint64_t generation=0;
    bool initialized=false, hasPreview=false;
    int64_t previewTick=0;
    double previous=0;

    static int index(int64_t tick) { return int((tick%3+3)%3); }
    bool ready(int64_t tick) const {
        const Slot& s=slots[index(tick)];
        return s.completed==strips && s.tick==tick;
    }
    Step advance(double ut,uint64_t key) {
        Step step;
        if (!valid(ut)) {
            *this=Schedule{};
            step.reset=true;
            return step;
        }
        int64_t now=int64_t(floor(ut/interval));
        if (!initialized || key!=generation) {
            *this=Schedule{};
            initialized=true;
            generation=key;
            step.reset=true;
        }
        if (ut<previous || ut>previous+interval) step.reset=true;
        previous=ut;
        if (!ready(now) && (!hasPreview || previewTick!=now)) {
            hasPreview=true;
            previewTick=now;
            step.write=step.first=step.second=preview;
            step.time=ut;
            step.reset=true;
            return step;
        }
        // Fill the current and next samples, then prepare the following
        // minute in the third slot. Never expose partially written data.
        for (int offset=0;offset<3;offset++) {
            int64_t tick=now+offset;
            if (ready(tick)) continue;
            step.write=index(tick);
            Slot& s=slots[step.write];
            if (s.tick!=tick) s={tick,0};
            step.strip=s.completed++;
            step.time=double(tick)*interval;
            break;
        }
        if (!ready(now)) {
            step.first=step.second=preview;
        } else {
            step.first=step.second=index(now);
            if (ready(now+1)) {
                step.second=index(now+1);
                step.blend=float(ut/interval-now);
            }
        }
        return step;
    }
};
} // namespace asvc_weather
