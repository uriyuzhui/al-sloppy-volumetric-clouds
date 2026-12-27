#pragma once
#include <math.h>

// Shared Earth optics for the renderer and offscreen reference. Direct and diffuse scattering in a spherical shell.
// Distances in km. Optical parameters and ozone profile follow Bruneton's
// Earth example (https://ebruneton.github.io/precomputed_atmospheric_scattering/
// atmosphere/demo/demo.cc.html). Equal incident irradiance per wavelength
// gives a white-balanced, fixed-exposure comparison across solar elevations.
template<int H,int S,int V,int A,int D,int E>
struct FlightAtmosphere {
    static constexpr double pi=3.141592653589793, sunRadius=.004675;
    struct Spectrum { double v[3]; };
    Spectrum solar[H+1][S+1], sky[V+1][A+1], beam[V+1];
    Spectrum diffuse[D+1][E+1];
    double R, eye, top, tangent, rayleigh[3], ozone[3];
    static constexpr double mie=.005328/1.2, albedo=.9, g=.8;

    static double clamp01(double x) { return fmin(1.,fmax(0.,x)); }
    static double mix(double a,double b,double u) { return a+(b-a)*u; }
    static int cell(double x,int n) { return x>=n ? n-1 : (int)x; }
    static double sq(double x) { return x*x; }
    static double root(double x) { return sqrt(fmax(0.,x)); }
    static double heightAt(double r,double mu,double t) {
        return root(r*r+t*(t+2*r*mu));
    }
    static void density(double h,double& gas,double& aerosol,double& o3) {
        gas=exp(-h/8.);
        aerosol=exp(-h/1.2);
        o3=clamp01(1-fabs(h-25)/15);
    }

    // A finite chord between camera and cloud. Sample the curved altitude
    // along it once at load time, independent of sunlight and weather.
    static double cloudOpticalDepth(double radius,double camera,double cloud,double range) {
        const double start=sq(radius+camera), end=sq(radius+cloud);
        const double u=clamp01((camera-14)/2);
        const double dust=mie*(1-u*u*(3-2*u));
        double sum=0;
        for (int i=0;i<96;i++) {
            double t=(i+.5)/96;
            double h=fmax(0.,root(mix(start,end,t)-t*(1-t)*sq(range))-radius);
            sum+=.01356*exp(-h/8.)+dust*exp(-h/1.2);
        }
        return range*sum/96;
    }

    static double cloudTransmissionAt(double depth,double camera,double lowScale) {
        double u=clamp01((camera-4)/5.5);
        return exp(-depth*mix(lowScale,1.,u*u*(3-2*u)));
    }

    // Solar optical paths are shared by all cameras at the same body radius.
    // Put extra samples near the ground and near the solar horizon.
    void prepare(double radius) {
        R=radius;
        top=R+80;
        const double wavelength[]={.680,.550,.440}; // micrometres
        const double crossSection[]={1.209e-25,3.5e-25,1.582e-26}; // mÂ²
        for (int k=0;k<3;k++) {
            rayleigh[k]=.00124062/sq(sq(wavelength[k]));
            ozone[k]=crossSection[k]*300*2.687e20/15;
        }
        for (int i=0;i<=H;i++) {
            double r=R+80*sq(double(i)/H);
            double horizon=-root(1-sq(R/r));
            for (int j=0;j<=S;j++) {
                double mu=mix(horizon,1,sq(double(j)/S));
                double end=root(top*top-r*r+sq(r*mu))-r*mu;
                double gas=0,dust=0,o3=0;
                for (int n=0;n<80;n++) {
                    double a,b,c;
                    density(heightAt(r,mu,end*(n+.5)/80)-R,a,b,c);
                    gas+=a; dust+=b; o3+=c;
                }
                for (int k=0;k<3;k++)
                    solar[i][j].v[k]=exp(-(gas*rayleigh[k]+dust*mie+o3*ozone[k])*end/80);
            }
        }
        // Mean incoming radiance for an isotropic second scattering event.
        // Resolve the terminator more finely than the day and night sides.
        for (int i=0;i<=D;i++) for (int j=0;j<=E;j++) {
            double r=R+80*sq(double(i)/D);
            double s=2.*j/E-1, up=s*fabs(s);
            Spectrum mean={};
            for (int y=0;y<16;y++) for (int x=0;x<6;x++) {
                double mu=(2*y+1)/16.-1;
                double nu=mu*up+root((1-mu*mu)*(1-up*up))*cos(pi*(x+.5)/6);
                bool ground=mu<-root(1-sq(R/r));
                Spectrum unused;
                Spectrum L=trace(r,mu,nu,up,ground,48,false,unused);
                for (int k=0;k<3;k++) mean.v[k]+=L.v[k]/96;
            }
            diffuse[i][j]=mean;
        }
    }

    Spectrum sunlight(double r,double mu) const {
        double horizon=-root(1-sq(R/r));
        if (mu<=horizon-sunRadius) return {};
        // Fraction of the solar disc above the local horizon.
        double x=fmin(1.,(mu-horizon)/sunRadius);
        double visible=x>=1 ? 1 : (acos(-x)+x*root(1-x*x))/pi;
        double a=H*sqrt(clamp01((r-R)/80));
        double b=S*sqrt(clamp01((mu-horizon)/(1-horizon)));
        int i=cell(a,H), j=cell(b,S);
        Spectrum result;
        for (int k=0;k<3;k++)
            result.v[k]=visible*mix(
                mix(solar[i][j].v[k],solar[i][j+1].v[k],b-j),
                mix(solar[i+1][j].v[k],solar[i+1][j+1].v[k],b-j),a-i);
        return result;
    }

    Spectrum indirect(double r,double mu) const {
        double a=D*sqrt(clamp01((r-R)/80));
        double b=.5*E*(1+copysign(sqrt(clamp01(fabs(mu))),mu));
        int i=cell(a,D), j=cell(b,E);
        Spectrum result;
        for (int k=0;k<3;k++)
            result.v[k]=mix(mix(diffuse[i][j].v[k],diffuse[i][j+1].v[k],b-j),
                            mix(diffuse[i+1][j].v[k],diffuse[i+1][j+1].v[k],b-j),a-i);
        return result;
    }

    Spectrum trace(double origin,double mu,double cosine,double sunUp,bool ground,
                   int steps,bool bounce,Spectrum& trans) const {
        double closest=-origin*mu;
        double miss2=origin*origin*(1-mu*mu);
        double half=root(top*top-miss2);
        double begin=fmax(0.,closest-half);
        double end=ground ? closest-root(R*R-miss2) : closest+half;
        double ds=fmax(0.,end-begin)/steps;
        double pr=3*(1+cosine*cosine)/(16*pi);
        double pm=(1-g*g)/(4*pi*pow(1+g*g-2*g*cosine,1.5));
        trans={{1,1,1}};
        Spectrum L={};
        for (int n=0;n<steps && ds>0;n++) {
            double t=begin+ds*(n+.5);
            double r=heightAt(origin,mu,t);
            double e=(origin*sunUp+t*cosine)/r;
            Spectrum direct=sunlight(r,e);
            Spectrum ambient=bounce ? indirect(r,e) : Spectrum{};
            double gas,dust,o3;
            density(r-R,gas,dust,o3);
            for (int k=0;k<3;k++) {
                double extinction=gas*rayleigh[k]+dust*mie+o3*ozone[k];
                double scatter=gas*rayleigh[k]*pr+dust*mie*albedo*pm;
                double source=direct.v[k]*scatter+ambient.v[k]*(gas*rayleigh[k]+dust*mie*albedo);
                double step=exp(-extinction*ds);
                L.v[k]+=trans.v[k]*source*(1-step)/extinction;
                trans.v[k]*=step;
            }
        }
        if (ground) {
            double e=(origin*sunUp+end*cosine)/R;
            Spectrum direct=sunlight(R,e);
            Spectrum ambient=bounce ? indirect(R,e) : Spectrum{};
            for (int k=0;k<3;k++)
                L.v[k]+=trans.v[k]*.06*(direct.v[k]*clamp01(e)/pi+ambient.v[k]);
        }
        return L;
    }

    // At fixed eye height and sun position, the view zenith and scattering
    // angle determine the complete path. Concentrate rows around the limb.
    void build(double radius,double height,double sunUp) {
        if (radius!=R) prepare(radius);
        eye=R+height;
        tangent=-root(1-sq(R/eye));
        for (int y=0;y<=V;y++) {
            double f=2.*y/V-1;
            double mu=tangent+f*f*(f<0 ? -1-tangent : 1-tangent);
            bool ground=f<0;
            for (int j=0;j<=A;j++) {
                double cosine=1-2*sq(double(j)/A);
                Spectrum trans;
                sky[y][j]=trace(eye,mu,cosine,sunUp,ground,96,true,trans);
                if (j==0) beam[y]=trans;
            }
        }
    }

    Spectrum sample(double mu,double cosine) const {
        double t=mu-tangent;
        double row=.5*V*(1+copysign(sqrt(clamp01(t/(t<0 ? -1-tangent : 1-tangent))),t));
        double col=A*sqrt(clamp01(.5*(1-cosine)));
        int i=cell(row,V), j=cell(col,A);
        double disk=t>=0 && cosine>cos(sunRadius) ? 1/(pi*sq(sunRadius)) : 0;
        Spectrum rgb;
        for (int k=0;k<3;k++) {
            double L=mix(mix(sky[i][j].v[k],sky[i][j+1].v[k],col-j),
                         mix(sky[i+1][j].v[k],sky[i+1][j+1].v[k],col-j),row-i);
            L+=disk*mix(beam[i].v[k],beam[i+1].v[k],row-i);
            rgb.v[k]=pow(1-exp(-16*L),1/2.2);
        }
        return rgb;
    }
};
