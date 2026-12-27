using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using UnityEngine;
using UnityEngine.Rendering;
using KSP.UI.Screens;
using System.Text.RegularExpressions;

[assembly: System.Reflection.AssemblyTitle("Al-Sloppy Volumetric Clouds")]
[assembly: System.Reflection.AssemblyVersion("0.1.2.0")]

namespace asvc
{
    // Load by absolute path. The .d3d11 extension keeps KSP's managed DLL discovery out.
    internal static class Native
    {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
        static extern IntPtr LoadLibraryW(string path);
        [DllImport("kernel32.dll", ExactSpelling = true)]
        static extern IntPtr GetProcAddress(IntPtr module, string name);

        internal delegate IntPtr SetupProc(IntPtr texture, byte[] noise, string shader);
        internal delegate int FlareProc(IntPtr texture);
        internal static FlareProc BindFlare;
        internal delegate int ExhaustProc(int id, IntPtr texture);
        internal static ExhaustProc SubmitExhaust;
        internal delegate int ParticleProc(int id, IntPtr black, IntPtr white);
        internal static ParticleProc SubmitParticles;
        internal delegate int ReloadProc(string shader);
        internal delegate void SubmitProc(int id, float[] values);
        internal delegate IntPtr SetupEarthProc(IntPtr texture, byte[] noise, string shader, byte[] atlas, int size);
        internal delegate IntPtr SetupEarthFileProc(IntPtr texture, byte[] noise, string shader, [MarshalAs(UnmanagedType.LPUTF8Str)] string path);
        internal delegate int OrbitDetailProc(float[] edges, int count);
        internal static OrbitDetailProc SetOrbitDetail;
        internal delegate void SubmitEarthProc(int id, float[] values, double time, ulong seed, int body, float[] axes);
        internal delegate void StatusProc(StringBuilder result, int length);
        internal static SetupProc Setup;
        internal static ReloadProc Reload;
        internal static SubmitProc Submit;
        internal static SetupEarthProc SetupEarth;
        internal static SetupEarthFileProc SetupEarthFile;
        internal static SubmitEarthProc SubmitEarth;
        internal static StatusProc Status;

        static T Bind<T>(IntPtr dll, string name) where T : class
        {
            return Marshal.GetDelegateForFunctionPointer(GetProcAddress(dll, name), typeof(T)) as T;
        }

        internal static void Load(string path)
        {
            IntPtr dll = LoadLibraryW(path);
            if (dll == IntPtr.Zero) throw new IOException("Could not load " + path);
            Setup = Bind<SetupProc>(dll,"Setup");
            Reload = Bind<ReloadProc>(dll,"Reload");
            BindFlare = Bind<FlareProc>(dll,"BindFlare");
            SubmitExhaust = Bind<ExhaustProc>(dll,"SubmitExhaust");
            SubmitParticles = Bind<ParticleProc>(dll,"SubmitParticles");
            Submit = Bind<SubmitProc>(dll,"SubmitFrame");
            SetupEarth = Bind<SetupEarthProc>(dll,"SetupEarth");
            IntPtr efPtr = GetProcAddress(dll, "SetupEarthFile");
            SetupEarthFile = efPtr != IntPtr.Zero ? Marshal.GetDelegateForFunctionPointer(efPtr, typeof(SetupEarthFileProc)) as SetupEarthFileProc : null;
            SetOrbitDetail = Bind<OrbitDetailProc>(dll,"SetOrbitDetail");
            SubmitEarth = Bind<SubmitEarthProc>(dll,"SubmitEarth");
            Status = Bind<StatusProc>(dll,"Status");
        }

        internal static string Report()
        {
            var text = new StringBuilder(4096);
            Status(text, text.Capacity);
            return text.ToString();
        }
    }

    internal sealed class Profile
    {
        public readonly float bottom, top, wind, cover, extinction, shadows, scale, divisor, steps, flip, diagnostics;
        public readonly int stage, sunlightProbes;
        public readonly float cameraTermination, horizonFade;
        public readonly bool horizonScattering;
        public const int DefaultSunlightProbes = 8;
        public const float DefaultCameraTermination = .03f;
        public readonly float haze, mapDivisor, stormTop, shafts, shine;
        public readonly bool earthWeather;
        public readonly float replayLow, replayMid, replayHigh, weatherLongitude, replaySpeed, overcastClosure;
        public readonly bool reducePausedRendering;
        public readonly bool menuClouds, restoreExhaust;
        public readonly string replayDefines;
        public readonly ulong seed;

        // Pair order matches the final four registers of the shader's Frame buffer.
        internal static readonly string[] OrbitKeys = {
            "orbitMip30Start", "orbitMip30End",
            "orbitMip30FarStart", "orbitMip30FarEnd",
            "orbitMip84Start", "orbitMip84End",
            "orbitLightMip30Start", "orbitLightMip30End",
            "orbitLightMip84Start", "orbitLightMip84End",
            "orbitReliefStart", "orbitReliefEnd",
            "orbitShadowStart", "orbitShadowEnd",
            "orbitLowShadowStart", "orbitLowShadowEnd"
        };
        public readonly float[] orbitDetail = {
            470,810, 1590,2270, 1350,1950, 320,620, 790,1280, 470,1250, 640,1410, 680,1480
        };

        public Profile(ConfigNode data, bool earth)
        {
            // Legacy overrides remain readable for installations without a replay.
            bottom = data.HasValue("base") ? Read(data,"base",100,30000) : (earth ? 1350 : 1550);
            top = data.HasValue("top") ? Read(data,"top",bottom+200,50000) : (earth ? 6900 : 5550);
            if (top < bottom+200) throw new FormatException("Invalid top");
            stormTop = data.HasValue("stormTop") ? Read(data,"stormTop",top,50000) :
                (data.HasValue("top") ? top : (earth ? 12500 : 8950));
            wind = data.HasValue("wind") ? Read(data,"wind",-200,200) : (earth ? 16 : 12);
            cover = data.HasValue("coverage") ? Read(data,"coverage",0,1) : (earth ? .36f : .45f);
            extinction = Read(data,"extinction",0,.02f);
            shadows = Read(data,"shadows",0,1);
            scale = Read(data,"scale",.1f,10);
            divisor = Mathf.Round(Read(data,"divisor",1,4));
            steps = Mathf.Round(Read(data,"steps",16,192));
            sunlightProbes = data.HasValue("sunlightProbes") ?
                (int)Read(data,"sunlightProbes",1,15) : DefaultSunlightProbes;
            cameraTermination = data.HasValue("cameraTermination") ?
                Read(data,"cameraTermination",.001f,.1f) : DefaultCameraTermination;
            flip = Mathf.Round(Read(data,"flipY",-1,1));
            haze = Read(data,"haze",0,1);
            horizonFade = data.HasValue("horizonFade") ? Read(data,"horizonFade",0,1) : .61f;
            horizonScattering = !data.HasValue("horizonScattering") || Read(data,"horizonScattering",0,1)==1;
            shafts = data.HasValue("sunShafts") ? Read(data,"sunShafts",0,1) : .8f;
            shine = data.HasValue("planetShine") ? Read(data,"planetShine",0,1) : .65f;
            mapDivisor = Mathf.Round(Read(data,"mapDivisor",1,4));
            diagnostics = Read(data,"diagnostics",0,5);
            stage = (int)Read(data,"stage",0,4);
            foreach (string key in new[]{"divisor","mapDivisor","steps","sunlightProbes","flipY","diagnostics","stage",
                "earthWeather","horizonScattering","menuClouds","restoreExhaust","reducePausedRendering"}) {
                if (!data.HasValue(key)) continue;
                float value=Read(data,key,-1,192);
                if (value!=Mathf.Round(value) || (key=="earthWeather" && (value<0 || value>1)) ||
                    (key=="reducePausedRendering" && (value<0 || value>1)))
                    throw new FormatException("Invalid "+key);
            }
            menuClouds = !data.HasValue("menuClouds") || Read(data,"menuClouds",0,1)==1;
            restoreExhaust = !data.HasValue("restoreExhaust") || Read(data,"restoreExhaust",0,1)==1;
            earthWeather = data.HasValue("earthWeather") && Read(data,"earthWeather",0,1) == 1;
            replayLow = data.HasValue("replayLow") ? Read(data,"replayLow",100,49998) : (earth ? 2500 : 3000);
            replayMid = data.HasValue("replayMid") ? Read(data,"replayMid",101,49999) : (earth ? 6500 : 11500);
            replayHigh = data.HasValue("replayHigh") ? Read(data,"replayHigh",102,50000) : (earth ? 12500 : 22000);
            if (!(replayLow < replayMid && replayMid < replayHigh))
                throw new FormatException("Expected replayLow < replayMid < replayHigh");
            for (int i=0; i<OrbitKeys.Length; i++) {
                string key=OrbitKeys[i];
                if (data.HasValue(key)) orbitDetail[i]=Read(data,key,0,100000);
                if (i%2==1 && orbitDetail[i]<=orbitDetail[i-1])
                    throw new FormatException(key+" must exceed "+OrbitKeys[i-1]);
            }
            weatherLongitude = data.HasValue("weatherLongitude") ? Read(data,"weatherLongitude",-180,180) : 0;
            replaySpeed = data.HasValue("replaySpeed") ? Read(data,"replaySpeed",0,100) : 1;
            overcastClosure = data.HasValue("overcastClosure") ? Read(data,"overcastClosure",0,1) : .6f;
            // Specialize only opt-in profiles so ordinary flight pays no per-probe branches.
            int sparse = Level(data,"sparseCumulus",1);
            int sun = Level(data,"distantSunProbes",15);
            int cutoff = Level(data,"weakLayerCut",2);
            int distant = Level(data,"distantSampling",2);
            int coarse = Level(data,"coarseWeather",1);
            replayDefines = (sparse==0 ? "" : "#define ASVC_SPARSE_CUMULUS 1\n")
                + (sun==0 ? "" : "#define ASVC_DISTANT_SUN "+sun.ToString(CultureInfo.InvariantCulture)+"\n")
                + (cutoff==0 ? "" : "#define ASVC_BLEND_CUT "+(cutoff==1 ? ".035" : ".05")+"\n")
                + (distant==0 ? "" : "#define ASVC_DISTANT_STEP "+(distant==1 ? "390" : "580")+"\n")
                + (coarse==0 ? "" : "#define ASVC_COARSE_WEATHER 1\n");
            reducePausedRendering = !data.HasValue("reducePausedRendering") ||
                Read(data,"reducePausedRendering",0,1) == 1;
            seed = data.HasValue("weatherSeed") ?
                ulong.Parse(data.GetValue("weatherSeed"),CultureInfo.InvariantCulture) : 73129UL;
        }

        static int Level(ConfigNode data, string key, int max)
        {
            if (!data.HasValue(key)) return 0;
            float value=Read(data,key,0,max);
            if (value!=Mathf.Round(value)) throw new FormatException("Invalid "+key);
            return (int)value;
        }

        static float Read(ConfigNode data, string key, float min, float max)
        {
            float value;
            if (!float.TryParse(data.GetValue(key), NumberStyles.Float, CultureInfo.InvariantCulture, out value)
                || !(value >= min && value <= max)) throw new FormatException("Invalid " + key);
            return value;
        }
    }

    // Pixel-aligned lettering below a supersampled weather symbol.
    internal static class ToolbarBadge
    {
        static readonly string[] Word = {
            ".##### ##.... .####. #####.",
            "###### ##.... ###### ######",
            "##.... ##.... ##..## ##..##",
            "#####. ##.... ##..## ######",
            ".##### ##.... ##..## #####.",
            "....## ##.... ##..## ##....",
            "###### ###### ###### ##....",
            "#####. ###### .####. ##...."
        };

        static bool Disc(double x,double y,double radius)
        {
            return x*x+y*y<=radius*radius;
        }

        static bool Cloud(double x,double y)
        {
            return Disc(x-10,y-16,5.5) || Disc(x-17,y-12,9) ||
                   Disc(x-26,y-15,6.5) || (x>=10 && x<=26 && y>=14 && y<=21.5);
        }

        static int Ink(double x,double y)
        {
            if (y>=24) {
                int u=(int)x-3, v=(int)y-26;
                if (u>=0 && u<31 && u%8<6 && v>=0 && v<8 && Word[v][u/8*7+u%8]=='#')
                    return 0xffffff;
                return 0x0a1a32;
            }
            if (Cloud(x,y)) return y>17 && !Cloud(x+1,y+2.5) ? 0xb8e4fa : 0xffffff;
            if (Cloud(x,y-1)) return 0x143454;
            if (Disc(x-27,y-9,6)) return 0xffc244;
            if (y>=23) return 0x368eb2;
            return 0x125084+(int)y*0x000303;
        }

        internal static byte[] Pixels()
        {
            var rgba=new byte[38*38*4];
            for (int y=0;y<38;y++) for (int x=0;x<38;x++) {
                int r=0,g=0,b=0;
                for (int j=0;j<4;j++) for (int i=0;i<4;i++) {
                    int c=Ink(x+(i+.5)/4,y+(j+.5)/4);
                    r+=c>>16; g+=(c>>8)&255; b+=c&255;
                }
                int k=((37-y)*38+x)*4;
                rgba[k]=(byte)(r/16); rgba[k+1]=(byte)(g/16);
                rgba[k+2]=(byte)(b/16); rgba[k+3]=255;
            }
            return rgba;
        }
    }

    [KSPAddon(KSPAddon.Startup.MainMenu, true)]
    public sealed class Sky : MonoBehaviour
    {
        const string Prefix = "[asvc] ";
        static readonly CameraEvent[] Stages = { CameraEvent.AfterForwardAlpha,
            CameraEvent.BeforeImageEffects, CameraEvent.AfterEverything, CameraEvent.AfterSkybox,
            CameraEvent.AfterForwardAlpha };
        CameraEvent stage;
        readonly float[] frame = new float[36];
        readonly float[] axes = new float[12];
        bool earthReady, earthReplay, earthReplayV2;
        readonly float[] menuAxes = new float[12];
        bool menuAxesReady;
        string generatorPath;
        DateTime generatorTime;
        readonly HashSet<int> seen = new HashSet<int>();
        string directory, shaderPath, configPath, status;
        DateTime shaderTime;
        Profile profile;
        IntPtr render;
        CommandBuffer buffer;
        Camera attached;
        int sequence, lastFrame;
        bool active = true;
        bool paused, ownsInterval;
        bool highQualityScreenshots;
        int screenshotRender = -1;
        bool screenshot;
        bool lastScaled;
        Camera stockCamera;
        bool stockInverted;
        float nextPoll;
        MainMenuEnvLogic menu;
        MeshFilter globe;
        Light menuSun;
        float nextMenuSearch;
        bool rss;
        Vessel plumeVessel;
        readonly List<Renderer> meshes = new List<Renderer>();
        readonly List<Renderer> plumes = new List<Renderer>();
        readonly List<Material> materials = new List<Material>();
        float nextPlumeSearch, lastExhaust;
        RenderTexture emission, backdrop;
        IntPtr emissionPtr, backdropPtr;
        float lastParticles;
        FXMonger manager;
        List<FXObject> bursts;
        readonly List<EffectDraw> draws = new List<EffectDraw>();
        readonly HashSet<Renderer> queued = new HashSet<Renderer>();
        readonly Plane[] frustum = new Plane[6];
        bool haveFrustum;
        static readonly System.Reflection.FieldInfo managerField = typeof(FXMonger).GetField("fetch",
            System.Reflection.BindingFlags.Static | System.Reflection.BindingFlags.NonPublic);
        static readonly System.Reflection.FieldInfo burstsField = typeof(FXMonger).GetField("explosionObjects",
            System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.NonPublic);
        string exhaustStatus;

        void Start()
        {
            DontDestroyOnLoad(gameObject);
            try
            {
                if (SystemInfo.graphicsDeviceType != GraphicsDeviceType.Direct3D11 ||
                    IntPtr.Size != 8 || !SystemInfo.usesReversedZBuffer ||
                    Application.platform != RuntimePlatform.WindowsPlayer)
                    throw new NotSupportedException("Requires Windows x64 D3D11 and reversed Z");
                directory = Path.Combine(KSPUtil.ApplicationRootPath,"GameData/AlSloppyVolumetricClouds/PluginData");
                shaderPath = Path.Combine(directory,"asvc.hlsl");
                // ModuleManager has finished patching by the main menu. Keep
                // the selected file hot-reloadable and restrict paths to shipped profiles.
                ConfigNode[] selectors = GameDatabase.Instance.GetConfigNodes("ASVC_SELECTION");
                string selected = selectors.Length == 0 ? "Kerbin" : selectors[0].GetValue("profile");
                if (selected != "Kerbin" && selected != "Earth")
                    throw new InvalidDataException("Invalid ASVC_SELECTION profile");
                configPath = Path.Combine(directory,selected == "Earth" ? "rss.cfg" : "home.cfg");
                Debug.Log(Prefix + "Selected profile " + selected);
                rss = selected == "Earth";
                if (rss) auroraAltitude=EarthAuroraAltitude();
                shaderTime = File.GetLastWriteTimeUtc(shaderPath);
                Native.Load(Path.Combine(directory,"asvc64.d3d11"));
                LoadPanel();
                startupDefines=profile.replayDefines;
                byte[] bytes = File.ReadAllBytes(Path.Combine(directory,"billow.raw"));
                if (bytes.Length != 128*128*128*4) throw new InvalidDataException("Invalid noise size");
                IntPtr anchor = Texture2D.whiteTexture.GetNativeTexturePtr();
                if (profile.earthWeather && (rss || File.Exists(Path.Combine(directory,"earth.bin"))))
                    SetupEarth(anchor,bytes);
                if (!earthReady) render = Native.Setup(anchor,bytes,File.ReadAllText(shaderPath));
                if (render == IntPtr.Zero) throw new InvalidOperationException(Native.Report());
                buffer = new CommandBuffer { name = "asvc / home world" };
                Camera.onPreCull += Prepare;
                Camera.onPreRender += DrawMapOverlays;
                Camera.onPostRender += RestoreMapOverlays;
                Debug.Log(Prefix + "Ready. Alt+C toggles clouds. Color space " + QualitySettings.activeColorSpace);
            }
            catch (Exception ex) { Debug.LogError(Prefix + ex); enabled = false; }
        }

        string startupDefines;
        string EarthSource()
        {
            string baseSrc = "#define ASVC_EARTH 1\n" + (earthReplay ? startupDefines : "") + File.ReadAllText(shaderPath);
            if (!earthReplay && !string.IsNullOrEmpty(generatorPath) && File.Exists(generatorPath))
                return baseSrc + "\n" + File.ReadAllText(generatorPath);
            return baseSrc;
        }

        void SetupEarth(IntPtr anchor, byte[] noise)
        {
            try
            {
                generatorPath = Path.Combine(directory,"synoptic.hlsl");
                generatorTime = File.Exists(generatorPath) ? File.GetLastWriteTimeUtc(generatorPath) : DateTime.MinValue;
                string path = Path.Combine(directory,"earth.bin");
                byte[] hdr = new byte[8];
                using (var fs = File.OpenRead(path))
                {
                    if (fs.Read(hdr, 0, 8) < 8)
                        throw new InvalidDataException("Earth atlas file too short");
                }
                bool isMagic = hdr[0] == (byte)'A' && hdr[1] == (byte)'S' &&
                               hdr[2] == (byte)'V' && hdr[3] == (byte)'R';
                uint ver = BitConverter.ToUInt32(hdr, 4);
                if (!rss && (!isMagic || (ver != 1 && ver != 2)))
                    throw new InvalidDataException("Kerbin requires ASVR replay data");
                if (isMagic && ver == 2)
                {
                    if (Native.SetupEarthFile == null)
                        throw new InvalidOperationException("Native plugin lacks SetupEarthFile for ASVR v2");
                    earthReplay = true;
                    earthReplayV2 = true;
                    render = Native.SetupEarthFile(anchor, noise, EarthSource(), path);
                    if (render == IntPtr.Zero)
                        throw new InvalidOperationException(Native.Report());
                    earthReady = true;
                    Debug.Log(Prefix + "Earth ERA5 streaming replay (ASVR v2) available");
                    return;
                }
                byte[] atlas = File.ReadAllBytes(path);
                bool isReplay = isMagic && ver == 1 && atlas.Length > 288;
                if (!isReplay && atlas.Length != 240*120*4*24)
                    throw new InvalidDataException("Invalid Earth atlas size");
                earthReplay = isReplay;
                earthReplayV2 = false;
                render = Native.SetupEarth(anchor,noise,EarthSource(),atlas,atlas.Length);
                if (render == IntPtr.Zero)
                    throw new InvalidOperationException(Native.Report());
                earthReady = true;
                Debug.Log(Prefix + (isReplay ? "Earth ERA5 replay weather available" : "Earth weather available"));
            }
            catch (Exception ex)
            {
                earthReplay = false;
                earthReplayV2 = false;
                Debug.LogWarning(Prefix + "Using procedural weather. Earth provider unavailable. " + ex.Message);
            }
        }

        void SetPausedRendering(bool value)
        {
            if (paused == value) return;
            paused = value;
            // Do not compete with another frame limiter or change VSync.
            if (paused && OnDemandRendering.renderFrameInterval == 1)
            {
                OnDemandRendering.renderFrameInterval = 2;
                ownsInterval = true;
            }
            else if (!paused && ownsInterval)
            {
                if (OnDemandRendering.renderFrameInterval == 2)
                    OnDemandRendering.renderFrameInterval = 1;
                ownsInterval = false;
            }
        }

        void OnDisable()
        {
            screenshot = false;
            SetPausedRendering(false);
        }

        void UpdateScreenshot()
        {
            // Stock ScreenShot and Historian both poll this binding in Update.
            // Leave the actual capture and GUI alone. A paused game may skip
            // renders, so expire the override after one render, not one update.
            int rendered = Time.renderedFrameCount;
            screenshot = active && highQualityScreenshots &&
                (GameSettings.TAKE_SCREENSHOT.GetKeyDown(false) ||
                 (screenshot && screenshotRender == rendered));
            screenshotRender = rendered;
            SetPausedRendering(active && !screenshot && profile.reducePausedRendering &&
                HighLogic.LoadedScene == GameScenes.FLIGHT && FlightDriver.Pause);
        }

        void Update()
        {
            if ((Input.GetKey(KeyCode.LeftAlt) || Input.GetKey(KeyCode.RightAlt)) && Input.GetKeyDown(KeyCode.C))
            {
                active = !active;
                Debug.Log(Prefix + "Active " + active);
            }
            UpdateScreenshot();
            if (emission != null && Time.realtimeSinceStartup-lastExhaust>2) ReleaseExhaust();
            if (backdrop != null && Time.realtimeSinceStartup-lastParticles>2) ReleaseBackdrop();
            EnsureToolbar();
            if (Time.realtimeSinceStartup < nextPoll) return;
            nextPoll = Time.realtimeSinceStartup + 1;
            try
            {
                DateTime time = File.GetLastWriteTimeUtc(shaderPath);
                DateTime generator = (earthReady && !earthReplay && File.Exists(generatorPath)) ? File.GetLastWriteTimeUtc(generatorPath) : generatorTime;
                if (time != shaderTime || generator != generatorTime)
                {
                    shaderTime = time;
                    generatorTime = generator;
                    if (Native.Reload(earthReady ? EarthSource() : File.ReadAllText(shaderPath)) == 0)
                        Debug.LogError(Prefix + Native.Report());
                    else Debug.Log(Prefix + "Updated shaders");
                }
                string current = Native.Report();
                if (show) RefreshStats(current);
                if (status != current) { status = current; Debug.Log(Prefix + current); }
            }
            catch (Exception ex) { Debug.LogError(Prefix + ex); }
        }

        string stats;
        float statsTime;
        int statsFrames;
        double cameraAltitude;
        float cameraFov;

        // Use the existing one-second poll. IMGUI only draws the cached text.
        void RefreshStats(string report)
        {
            float now = Time.realtimeSinceStartup;
            int frames = Time.renderedFrameCount;
            float elapsed = now-statsTime;
            string fps = elapsed > .1f ? ((frames-statsFrames)/elapsed).ToString("F1") : "--";
            statsTime = now;
            statsFrames = frames;
            stats = "Renderer   " + fps + " FPS";
            if (!active || sequence == 0 || Time.frameCount-lastFrame > OnDemandRendering.renderFrameInterval+1)
            {
                stats += active ? "   Waiting for camera" : "   Clouds disabled";
                return;
            }
            stats += String.Format(CultureInfo.InvariantCulture,
                "   {0:F2} km   FOV {1:F1} deg   {2} steps", cameraAltitude*.001, cameraFov, frame[25]);
            if (!report.StartsWith("Rendering ", StringComparison.Ordinal))
            {
                stats += "\n" + report.Substring(0, Math.Min(100, report.Length));
                return;
            }
            stats += "\n" + report.Replace(" color ", "\nColor ").Replace(" history ", "\nHistory ")
                                  .Replace(" weather ", "\nWeather ");
        }

        ApplicationLauncherButton button;
        Texture2D icon;
        bool show, semanticMap;
        int rayView;
        Rect panel = new Rect(120,95,390,490);
        Vector2 scroll;
        string notice = "";
        static readonly string[] generalKeys = {
            "divisor","mapDivisor","steps","sunlightProbes","cameraTermination",
            "extinction","sunShafts","planetShine","shadows","haze","scale","flipY",
            "diagnostics","stage","reducePausedRendering","menuClouds","restoreExhaust",
            "earthWeather","overcastClosure","horizonFade","horizonScattering","sparseCumulus","distantSunProbes",
            "weakLayerCut","distantSampling","coarseWeather"
        };
        static readonly string[] keys = PanelKeys();
        static string[] PanelKeys()
        {
            var all = new List<string>(generalKeys);
            all.AddRange(Profile.OrbitKeys);
            return all.ToArray();
        }
        static bool QualityOption(string key)
        {
            return key=="sparseCumulus" || key=="distantSunProbes" || key=="weakLayerCut"
                || key=="distantSampling" || key=="coarseWeather";
        }
        string[] values, original;

        void LoadPanel()
        {
            ConfigNode node = ConfigNode.Load(configPath).GetNode("ASVC");
            Profile next = new Profile(node, Path.GetFileName(configPath) == "rss.cfg");
            var fields = new string[keys.Length];
            for (int i=0;i<keys.Length;i++)
            {
                string k=keys[i];
                fields[i]=node.GetValue(k) ?? (
                    i>=generalKeys.Length ? next.orbitDetail[i-generalKeys.Length].ToString(CultureInfo.InvariantCulture) :
                    QualityOption(k) ? "0" :
                    k=="sunlightProbes" ? Profile.DefaultSunlightProbes.ToString(CultureInfo.InvariantCulture) :
                    k=="cameraTermination" ? Profile.DefaultCameraTermination.ToString(CultureInfo.InvariantCulture) :
                    k=="horizonFade" ? "0.61" : k=="overcastClosure" ? "0.6" : k=="earthWeather" ? "0" :
                    k=="sunShafts" ? "0.8" : k=="planetShine" ? "0.65" : "1");
            }
            if (Native.SetOrbitDetail(next.orbitDetail,next.orbitDetail.Length)==0)
                throw new InvalidOperationException("Invalid orbital detail settings");
            original=fields;
            values=(string[])fields.Clone();
            profile=next;
        }

        void ReloadPanel()
        {
            try
            {
                // Merge only edited keys into the latest disk copy, retaining comments.
                string disk=File.ReadAllText(configPath), text=disk;
                ConfigNode node=ConfigNode.Load(configPath).GetNode("ASVC");
                for (int i=0;i<keys.Length;i++)
                {
                    if (values[i]==original[i]) continue;
                    string key=keys[i], value=values[i].Trim();
                    if (!Regex.IsMatch(value,@"^[0-9.eE+\-]+$")) throw new FormatException("Invalid "+key);
                    string pattern=@"(?m)^([ \t]*"+key+@"[ \t]*=[ \t]*)[^\s/]+";
                    if (node.HasValue(key)) {
                        var match=new Regex(pattern);
                        if (!match.IsMatch(text)) throw new FormatException("Check "+key+" in file");
                        text=match.Replace(text,"${1}"+value,1);
                    } else text=text.Insert(text.LastIndexOf('}'),"    "+key+" = "+value+Environment.NewLine);
                    node.SetValue(key,value,true);
                }
                new Profile(node, Path.GetFileName(configPath) == "rss.cfg");
                if (text!=disk) {
                    string temp=configPath+".tmp";
                    File.WriteAllText(temp,text);
                    File.Replace(temp,configPath,null);
                }
                LoadPanel();
                notice=profile.earthWeather && !earthReady ?
                    "Procedural weather. Add earth.bin and restart for replay." :
                    profile.replayDefines!=startupDefines ? "Saved. Restart KSP for shader options." : "Profile reloaded.";
                Debug.Log(Prefix+notice);
            }
            catch (Exception e) { notice="Reload failed. "+e.Message; }
        }

        void EnsureToolbar()
        {
            if (button!=null || !ApplicationLauncher.Ready || ApplicationLauncher.Instance==null) return;
            if (icon==null) {
                icon=new Texture2D(38,38,TextureFormat.RGBA32,false);
                icon.filterMode=FilterMode.Point;
                icon.LoadRawTextureData(ToolbarBadge.Pixels());
                icon.Apply();
            }
            button=ApplicationLauncher.Instance.AddModApplication(
                delegate {
                    statsTime=Time.realtimeSinceStartup;
                    statsFrames=Time.renderedFrameCount;
                    stats="Renderer   Sampling...";
                    show=true;
                },delegate { show=false; },null,null,null,null,
                ApplicationLauncher.AppScenes.FLIGHT | ApplicationLauncher.AppScenes.MAPVIEW |
                ApplicationLauncher.AppScenes.SPACECENTER | ApplicationLauncher.AppScenes.TRACKSTATION,icon);
        }

        void OnGUI()
        {
            if (!show || button==null || values==null) return;
            panel.height=Mathf.Min(620,Screen.height-20);
            panel.x=Mathf.Clamp(panel.x,0,Mathf.Max(0,Screen.width-panel.width));
            panel.y=Mathf.Clamp(panel.y,0,Mathf.Max(0,Screen.height-panel.height));
            panel=GUILayout.Window(GetInstanceID(),panel,DrawPanel,"ASVC   /   "+Path.GetFileName(configPath));
        }

        void DrawPanel(int id)
        {
            GUILayout.Label("Alt+C   Toggle clouds");
            active=GUILayout.Toggle(active,"Clouds enabled");
            highQualityScreenshots=GUILayout.Toggle(highQualityScreenshots,"High-quality F1 screenshot");
            bool replay = earthReady && earthReplay && profile.earthWeather;
            if (replay) {
                semanticMap=GUILayout.Toggle(semanticMap,"Show regional cloud cover");
                if (!semanticMap) {
                    rayView=GUILayout.Toolbar(rayView,new[]{"Normal","Fresh rays","Probe count"});
                    if (rayView==1) GUILayout.Label("Flight   Green = traced now   Dark = reused");
                    if (rayView==2) {
                        GUILayout.Label("Flight   Blue 1–8   Teal 9–24   Yellow 25–48");
                        GUILayout.Label("Orange 49–96   Pink 97+   Dark = zero");
                    }
                }
            }
            if (replay && semanticMap) {
                GUILayout.Label("Dark = clear    Blue = few    Green = scattered");
                GUILayout.Label("Orange = broken    White = overcast");
            } else if (!replay || rayView==0) GUILayout.Label("Divisor 1 = full resolution. Switches use 0 or 1.");
            float reserved = 24 + (replay ? (semanticMap ? 354 : rayView==2 ? 387 : 358) : 300);
            scroll=GUILayout.BeginScrollView(scroll,GUILayout.Height(Mathf.Max(40,panel.height-reserved)));
            for (int i=0;i<keys.Length;i++) {
                if (!replay && (i>=generalKeys.Length || keys[i]=="overcastClosure" || QualityOption(keys[i]))) continue;
                if (keys[i]=="horizonFade" && !replay) continue;
                if (keys[i]=="horizonScattering" && (!replay || Path.GetFileName(configPath)!="rss.cfg")) continue;
                if (i==generalKeys.Length) GUILayout.Label("Orbit detail (m/pixel, reloadable)");
                if (keys[i]=="sparseCumulus") GUILayout.Label("Experimental replay options (restart KSP)");
                GUILayout.BeginHorizontal();
                GUILayout.Label(keys[i]+(values[i]!=original[i] ? " *" : ""),GUILayout.Width(185));
                values[i]=GUILayout.TextField(values[i],32,GUILayout.Width(135));
                GUILayout.EndHorizontal();
            }
            GUILayout.EndScrollView();
            GUILayout.Label(notice=="" ? "Reload saves starred edits and reads the file." : notice);
            GUILayout.BeginHorizontal();
            if (GUILayout.Button("Discard edits")) { values=(string[])original.Clone(); notice=""; }
            if (GUILayout.Button("Reload config")) ReloadPanel();
            if (GUILayout.Button("Close")) { show=false; button.SetFalse(false); }
            GUILayout.EndHorizontal();
            GUILayout.Box(stats, GUILayout.Width(370), GUILayout.Height(100));
            GUI.DragWindow(new Rect(0,0,panel.width,24));
        }

        void Put(int i, Vector3 xyz, float w)
        {
            frame[i] = xyz.x; frame[i+1] = xyz.y; frame[i+2] = xyz.z; frame[i+3] = w;
        }

        // KSP's relative surface vectors and world positions can differ by
        // a rotation on RSS. Query the geographic coordinates of the three
        // world-space frame directions, then transpose into shader rows.
        void GeographicColumn(int i, CelestialBody body, Vector3 worldAxis)
        {
            Vector3d point = body.position + (Vector3d)worldAxis * body.Radius;
            double lat = body.GetLatitude(point) * (Math.PI/180);
            double lon = body.GetLongitude(point) * (Math.PI/180);
            axes[i] = (float)(Math.Cos(lat)*Math.Cos(lon));
            axes[i+4] = (float)Math.Sin(lat);
            axes[i+8] = (float)(Math.Cos(lat)*Math.Sin(lon));
        }

        // Rotate geographic coordinates, never the camera or the light.
        void SubmitWeather(double time,int bodyId)
        {
            if (earthReplay)
            {
                double angle=profile.weatherLongitude*(Math.PI/180);
                double c=Math.Cos(angle), s=Math.Sin(angle);
                for (int i=0;i<3;i++) {
                    double x=axes[i], z=axes[i+8];
                    axes[i]=(float)(x*c-z*s);
                    axes[i+8]=(float)(x*s+z*c);
                }
                // The fourth column is padding in the 3x3 geographic transform.
                axes[3]=profile.replayLow;
                axes[7]=profile.replayMid;
                axes[11]=profile.replayHigh;
                // Negative values distinguish replay closure from old clients'
                // nonnegative procedural coverage without changing the frame ABI.
                frame[22]=-1f-profile.overcastClosure;
                // Replay derives phase from UT. Use the otherwise unused
                // phase slot to signal a fade (including zero) to the renderer.
                frame[26]=-(profile.horizonScattering ? 10f : 12f)-profile.horizonFade;
                time*=profile.replaySpeed;
            }
            Native.SubmitEarth(sequence,frame,time,profile.seed,bodyId,axes);
        }

        // The title scene has a rotating display mesh, no flight frame.
        // Kopernicus replaces the inactive stock Kerbin with a new Rotato.
        void PrepareMenu(Camera cam)
        {
            if (!profile.menuClouds || cam.targetTexture != null) return;
            if (menu == null || globe == null || !globe.gameObject.activeInHierarchy)
            {
                if (Time.realtimeSinceStartup < nextMenuSearch) return;
                nextMenuSearch = Time.realtimeSinceStartup + 1;
                menu = FindObjectOfType<MainMenuEnvLogic>();
                globe = null;
                if (menu == null || menu.areas == null) return;
                foreach (GameObject area in menu.areas)
                {
                    if (area == null || !area.activeInHierarchy) continue;
                    foreach (Rotato spin in area.GetComponentsInChildren<Rotato>())
                    {
                        MeshFilter mesh = spin.GetComponent<MeshFilter>();
                        if (mesh == null || mesh.sharedMesh == null) continue;
                        string name = spin.name.Replace("(Clone)","").Trim();
                        if (name == "Kerbin" || name == "Earth") globe = mesh;
                    }
                }
                if (globe == null) return;
                menuAxesReady = ComputeMenuAxes(globe.sharedMesh);
                menuSun = null;
                foreach (Light lamp in FindObjectsOfType<Light>())
                    if (lamp.type == LightType.Directional && lamp.enabled &&
                        (lamp.cullingMask & (1 << globe.gameObject.layer)) != 0 &&
                        (menuSun == null || lamp.intensity > menuSun.intensity)) menuSun = lamp;
            }
            if (cam != menu.landscapeCamera || globe.sharedMesh == null ||
                (cam.cullingMask & (1 << globe.gameObject.layer)) == 0) return;
            Transform planet = globe.transform, t = cam.transform;
            Bounds bounds = globe.sharedMesh.bounds;
            float radius = Mathf.Abs(planet.lossyScale.x)*bounds.extents.x;
            if (radius <= 0) return;
            float metres = rss ? 6371000f : 600000f;
            float units = metres/radius;
            Quaternion basis = Quaternion.Inverse(planet.rotation);
            Vector3 offset = (t.position-planet.TransformPoint(bounds.center))*units;
            if (offset.magnitude <= metres || offset.magnitude > 60*metres) return;
            float tan = Mathf.Tan(cam.fieldOfView*Mathf.Deg2Rad*.5f);
            float flip = profile.flip != 0 ? profile.flip :
                (cam.actualRenderingPath == RenderingPath.DeferredShading ? -1 : 1);
            Put(0,basis*offset,metres);
            Put(4,basis*t.right*(tan*cam.aspect),cam.nearClipPlane*units);
            Put(8,basis*t.up*(tan*flip),cam.farClipPlane*units);
            // Distinguish the landscape pass from scaled flight and map views.
            Put(12,basis*t.forward,2);
            Put(16,basis*(menuSun == null ? offset.normalized : -menuSun.transform.forward),profile.shadows);
            SetWeather(Time.time,true,false);
            if (seen.Add(cam.GetInstanceID()))
                Debug.Log(Prefix+"Menu globe "+planet.name+" camera "+cam.name+" radius "+radius
                    +" stage "+CameraEvent.BeforeForwardAlpha);
            ++sequence;
            if (earthReady && profile.earthWeather)
            {
                Array.Copy(menuAxes,axes,12);
                SubmitWeather(earthReplay ? 0.0 : Time.time,globe.GetInstanceID());
            }
            else
                Native.Submit(sequence,frame);
            // The submenu labels are transparent meshes on this camera.
            // Composite after opaque globe depth but before those labels.
            Attach(cam,false,CameraEvent.BeforeForwardAlpha);
        }

        // Fit geographic axes (0E, North, 90E) in the menu globe's local mesh space
        // from its equirectangular UVs (KSP/RSS convention: lon = (0.25 - u) * 2pi).
        bool ComputeMenuAxes(Mesh mesh)
        {
            // Default KSP CelestialBody orientation (+X=0E, +Y=North, +Z=90E)
            Array.Clear(menuAxes,0,12);
            menuAxes[0]=1f; menuAxes[5]=1f; menuAxes[10]=1f;
            if (mesh == null || !mesh.isReadable) return false;
            Vector3[] verts = mesh.vertices;
            Vector2[] uvs = mesh.uv;
            if (verts == null || uvs == null || verts.Length != uvs.Length || verts.Length < 16) return false;
            Vector3 acc0 = Vector3.zero, acc90 = Vector3.zero, accN = Vector3.zero;
            int count = 0;
            for (int i = 0; i < verts.Length; i++)
            {
                Vector3 n = verts[i].normalized;
                if (n.sqrMagnitude < .5f) continue;
                float v = uvs[i].y;
                if (Mathf.Abs(n.y) > .6f)
                    accN += (v > .5f ? n : -n);
                if (Mathf.Abs(n.y) < .35f)
                {
                    // On KSP/RSS equirectangular spheres u=0.25 is 0E, u=0 is 90E, u=0.5 is 90W.
                    float lon = (0.25f - uvs[i].x) * 6.2831853f;
                    float c = Mathf.Cos(lon), s = Mathf.Sin(lon);
                    Vector3 eq = new Vector3(n.x, 0f, n.z);
                    acc0 += eq * c;
                    acc90 += eq * s;
                    count++;
                }
            }
            if (count < 8 || acc0.sqrMagnitude < 1e-4f || acc90.sqrMagnitude < 1e-4f) return false;
            Vector3 north = accN.sqrMagnitude > 1e-4f ? accN.normalized : Vector3.up;
            Vector3 lon0 = (acc0 - north * Vector3.Dot(acc0, north)).normalized;
            Vector3 lon90 = (acc90 - north * Vector3.Dot(acc90, north) - lon0 * Vector3.Dot(acc90, lon0)).normalized;
            menuAxes[0]=lon0.x; menuAxes[1]=lon0.y; menuAxes[2]=lon0.z;
            menuAxes[4]=north.x; menuAxes[5]=north.y; menuAxes[6]=north.z;
            menuAxes[8]=lon90.x; menuAxes[9]=lon90.y; menuAxes[10]=lon90.z;
            Debug.Log(Prefix + "Menu globe geo axes 0E=" + lon0 + " N=" + north + " 90E=" + lon90);
            return true;
        }

        static bool IsEmission(Material material)
        {
            if (material == null || material.shader == null) return false;
            string name = material.shader.name;
            return name.StartsWith("Waterfall/Additive",StringComparison.OrdinalIgnoreCase) ||
                   name.StartsWith("Waterfall/Billboard (Additive",StringComparison.OrdinalIgnoreCase);
        }

        void FindPlumes(Component root,bool checkWaterfall=true)
        {
            root.GetComponentsInChildren<Renderer>(true,meshes);
            foreach (Renderer mesh in meshes)
            {
                if (mesh == null) continue;
                if (mesh is ParticleSystemRenderer || mesh is TrailRenderer)
                {
                    if (!plumes.Contains(mesh)) plumes.Add(mesh);
                    continue;
                }
                if (!checkWaterfall) continue;
                mesh.GetSharedMaterials(materials);
                foreach (Material material in materials)
                {
                    if (!IsEmission(material)) continue;
                    if (!plumes.Contains(mesh)) plumes.Add(mesh);
                    break;
                }
            }
            materials.Clear();
            meshes.Clear();
        }

        void ReleaseBackdrop()
        {
            if (backdrop == null) return;
            Native.SubmitParticles(0,IntPtr.Zero,IntPtr.Zero);
            Destroy(backdrop);
            backdrop = null;
            backdropPtr = IntPtr.Zero;
        }

        void ReleaseExhaust()
        {
            ReleaseBackdrop();
            if (emission == null) return;
            Native.SubmitExhaust(0,IntPtr.Zero);
            Destroy(emission);
            emission = null;
            emissionPtr = IntPtr.Zero;
        }

        static IntPtr AllocateCapture(int w,int h,string label,out RenderTexture texture)
        {
            texture = new RenderTexture(w,h,0,RenderTextureFormat.ARGBHalf,RenderTextureReadWrite.Linear);
            texture.name = label;
            return texture.Create() ? texture.GetNativeTexturePtr() : IntPtr.Zero;
        }

        bool BindExhaust(Camera cam,bool particles)
        {
            int w=cam.pixelWidth, h=cam.pixelHeight;
            if (w<=0 || h<=0) return false;
            lastExhaust=Time.realtimeSinceStartup;
            if (emission == null || !emission.IsCreated() || emission.width!=w || emission.height!=h)
            {
                ReleaseExhaust();
                emissionPtr = AllocateCapture(w,h,"ASVC foreground on black",out emission);
            }
            if (emissionPtr==IntPtr.Zero) return false;
            if (!particles) return Native.SubmitExhaust(sequence,emissionPtr)!=0;
            lastParticles=lastExhaust;
            if (backdrop==null || !backdrop.IsCreated())
            {
                ReleaseBackdrop();
                backdropPtr = AllocateCapture(w,h,"ASVC foreground on white",out backdrop);
            }
            return backdropPtr!=IntPtr.Zero && Native.SubmitParticles(sequence,emissionPtr,backdropPtr)!=0;
        }

        void ReportExhaust(string state)
        {
            if (state==exhaustStatus) return;
            exhaustStatus=state;
            Debug.Log(Prefix+"Foreground "+state+", draws "+draws.Count);
        }

        struct EffectDraw : IComparable<EffectDraw>
        {
            public Renderer mesh;
            public Material material;
            public int index, queue, order, tie;
            public float distance;
            public int CompareTo(EffectDraw other)
            {
                int c=order.CompareTo(other.order);
                if (c==0) c=queue.CompareTo(other.queue);
                if (c==0) c=other.distance.CompareTo(distance);
                return c==0 ? tie.CompareTo(other.tie) : c;
            }
        }

        // Replay only local effects, never arbitrary transparent scene meshes
        // (Scatterer sky, ocean, flare, glass or screen-space distortion).
        bool QueueEffect(Camera cam,Renderer mesh)
        {
            if (mesh==null || !mesh.enabled || !mesh.gameObject.activeInHierarchy ||
                (cam.cullingMask & (1 << mesh.gameObject.layer))==0 || !queued.Add(mesh)) return false;
            var particles=mesh as ParticleSystemRenderer;
            var trail=mesh as TrailRenderer;
            bool local=particles!=null || trail!=null;
            Bounds bounds=mesh.bounds;
            float distance=(bounds.center-cam.transform.position).sqrMagnitude;
            if (local)
            {
                // Without per-particle depth, distant effects may be behind a bank.
                if (distance>512f*512f || (trail!=null && trail.positionCount<2)) return false;
                if (particles!=null)
                {
                    var ps=particles.GetComponent<ParticleSystem>();
                    if (ps==null || ps.particleCount==0) return false;
                }
                if (!haveFrustum)
                {
                    GeometryUtility.CalculateFrustumPlanes(cam,frustum);
                    haveFrustum=true;
                }
                if (!GeometryUtility.TestPlanesAABB(frustum,bounds)) return false;
            }
            bool needsBackdrop=false;
            mesh.GetSharedMaterials(materials);
            for (int index=0;index<materials.Count;index++)
            {
                Material material=materials[index];
                if (material==null || material.shader==null) continue;
                if (!IsEmission(material))
                {
                    if (!local || material.renderQueue<=2500 || material.renderQueue>=4000) continue;
                    string name=material.shader.name;
                    if (name.IndexOf("distort",StringComparison.OrdinalIgnoreCase)>=0 ||
                        name.IndexOf("refract",StringComparison.OrdinalIgnoreCase)>=0 ||
                        (material.HasProperty("_ZWrite") && material.GetFloat("_ZWrite")>0)) continue;
                    needsBackdrop=true;
                }
                draws.Add(new EffectDraw { mesh=mesh,material=material,index=index,queue=material.renderQueue,
                    order=mesh.sortingOrder,distance=distance,tie=draws.Count });
            }
            materials.Clear();
            return needsBackdrop;
        }

        // KSP registers explosions, debris and splashes in LateUpdate. Read
        // its live list before culling, including after the last part dies.
        // These two fields are optional and are never modified by ASVC.
        bool QueueBursts(Camera cam)
        {
            if (manager==null && managerField!=null && burstsField!=null)
            {
                manager=managerField.GetValue(null) as FXMonger;
                bursts=manager==null ? null : burstsField.GetValue(manager) as List<FXObject>;
            }
            if (bursts==null) return false;
            bool particles=false;
            foreach (FXObject burst in bursts)
            {
                if (burst==null || burst.effectObj==null) continue;
                burst.effectObj.GetComponentsInChildren<Renderer>(false,meshes);
                foreach (Renderer mesh in meshes) particles |= QueueEffect(cam,mesh);
                meshes.Clear();
            }
            return particles;
        }

        void Replay(RenderTexture texture,Color clear)
        {
            buffer.SetRenderTarget(new RenderTargetIdentifier(texture),BuiltinRenderTextureType.CameraTarget);
            buffer.ClearRenderTarget(false,true,clear);
            foreach (EffectDraw draw in draws)
                buffer.DrawRenderer(draw.mesh,draw.material,draw.index,0);
        }

        void CaptureExhaust(Camera cam)
        {
            if (!profile.restoreExhaust || profile.diagnostics!=0) return;
            if (cam.allowMSAA && QualitySettings.antiAliasing>1 &&
                cam.actualRenderingPath!=RenderingPath.DeferredShading)
            {
                ReportExhaust("skipped for multisampled depth");
                return;
            }
            Vessel vessel=FlightGlobals.ActiveVessel;
            if (vessel!=plumeVessel || Time.realtimeSinceStartup>=nextPlumeSearch)
            {
                plumeVessel=vessel;
                nextPlumeSearch=Time.realtimeSinceStartup+.5f;
                plumes.Clear();
                if (vessel!=null)
                {
                    FindPlumes(vessel);
                    foreach (Part part in vessel.parts)
                        if (part!=null && !part.transform.IsChildOf(vessel.transform))
                            FindPlumes(part,part.Modules.Contains("ModuleWaterfallFX"));
                }
            }
            haveFrustum=false;
            bool particles=QueueBursts(cam);
            if (vessel!=null)
                foreach (Renderer mesh in plumes) particles |= QueueEffect(cam,mesh);
            queued.Clear();
            if (draws.Count==0) { ReportExhaust("idle"); return; }
            if (BindExhaust(cam,particles))
            {
                // An additive-only plume needs just the original black pass.
                if (particles) draws.Sort();
                Replay(emission,Color.clear);
                if (particles) Replay(backdrop,Color.white);
                ReportExhaust(particles ? "particles" : "additive");
            }
            else ReportExhaust("texture binding failed");
            draws.Clear();
        }

        void Prepare(Camera cam)
        {
            // Keep the buffer through all post-render events, including image effects.
            if (cam == attached) Detach(cam);
            GameScenes scene = HighLogic.LoadedScene;
            if (!active || cam.cameraType != CameraType.Game || cam.orthographic) return;
            if (scene == GameScenes.MAINMENU) { PrepareMenu(cam); return; }
            if ((scene != GameScenes.FLIGHT && scene != GameScenes.SPACECENTER && scene != GameScenes.TRACKSTATION)
                || Planetarium.fetch == null) return;
            bool scaled = scene == GameScenes.TRACKSTATION || (scene == GameScenes.FLIGHT && MapView.MapIsEnabled);
            bool first = seen.Add(cam.GetInstanceID());
            if (first)
                Debug.Log(Prefix + scene + " " + cam.name + " z " + cam.nearClipPlane + ".." + cam.farClipPlane
                    + " fov " + cam.fieldOfView + " path " + cam.actualRenderingPath + " target " + cam.targetTexture);
            if (cam.targetTexture != null) return;
            if (scaled ? cam.name != "Camera ScaledSpace" : cam.name != "Camera 00") return;
            CelestialBody body = Planetarium.fetch.Home;
            CelestialBody star = Planetarium.fetch.Sun;
            if (body == null || star == null || !body.atmosphere || body.bodyTransform == null) return;

            Transform t = cam.transform;
            Vector3d position = scaled ? ScaledSpace.ScaledToLocalSpace(t.position) : (Vector3d)t.position;
            Vector3d offset = position - body.position;
            if (offset.magnitude > body.Radius * 60 || offset.magnitude < body.Radius * .9) return;
            // Measure the length of a unit in the current planetarium frame.
            // Subtracting transformed points also cancels the floating origin.
            float units = scaled ? (float)(ScaledSpace.ScaledToLocalSpace(Vector3.right)
                - ScaledSpace.ScaledToLocalSpace(Vector3.zero)).magnitude : 1f;
            double time = Planetarium.GetUniversalTime();
            // Only the selected home world can use the provider. Keep the
            // existing RSS body guard for the legacy synoptic preview.
            bool useWeather = earthReady && profile.earthWeather &&
                (rss ? body.Radius > 6300000 && body.Radius < 6450000 &&
                    (body.bodyName == "Earth" || body.bodyName == "Kerbin")
                 : earthReplay && body.bodyName == "Kerbin");
            bool staticReplay = useWeather && earthReplay;
            double phase = staticReplay ? 0.0 : time * profile.wind / body.Radius;
            Quaternion basis = Quaternion.AngleAxis((float)(-phase * Mathf.Rad2Deg % 360), Vector3.up)
                             * Quaternion.Inverse(body.bodyTransform.rotation);
            float tan = Mathf.Tan(cam.fieldOfView * Mathf.Deg2Rad * .5f);
            Put(0, basis * (Vector3)offset, (float)body.Radius);
            float near = cam.nearClipPlane, far = cam.farClipPlane;
            if (!rss && !scaled)
            {
                // Reconstruct the clip pair encoded in the actual reversed-Z
                // projection. Rounding m22 at a high far/near ratio can move
                // terrain kilometres in front of an orbital cloud deck.
                Matrix4x4 gpu = GL.GetGPUProjectionMatrix(cam.projectionMatrix, false);
                if (gpu.m22 >= 0 && gpu.m23 > 0 && gpu.m32 == -1 && gpu.m33 == 0)
                {
                    near = gpu.m23 / (1 + gpu.m22);
                    far = gpu.m22 > 0 ? gpu.m23 / gpu.m22 : float.MaxValue;
                }
            }
            Put(4, (basis * t.right) * (tan * cam.aspect), near * units);
            // KSP keeps Camera 00's original image orientation when a mod
            // disables MSAA in flight. Remember it per camera, including
            // when flipY is temporarily overridden in the settings panel.
            bool stockFlight = !rss && !scaled && scene == GameScenes.FLIGHT;
            if (stockFlight && stockCamera != cam)
            {
                stockCamera = cam;
                stockInverted = cam.allowMSAA && QualitySettings.antiAliasing > 1;
            }
            if (scaled) FindMapFlare(cam);
            float flip = profile.flip;
            if (flip == 0)
            {
                bool inverted = cam.actualRenderingPath == RenderingPath.DeferredShading ||
                    (cam.actualRenderingPath == RenderingPath.Forward &&
                     ((stockFlight && stockInverted) || (scaled && mapHook!=null)));
                flip = inverted ? -1 : 1;
            }
            Put(8, (basis * t.up) * (tan * flip), far * units);
            Put(12, basis * t.forward, scaled ? 1 : 0);
            Put(16, basis * (Vector3)(star.position-body.position).normalized, profile.shadows);
            bool hold = scene == GameScenes.FLIGHT && FlightDriver.Pause;
            SetWeather(time,scaled,hold);
            CameraEvent drawStage = Stages[profile.stage];
            if (first || sequence == 0 || scaled != lastScaled) Debug.Log(Prefix + "Selected " + cam.name + " altitude " + (offset.magnitude-body.Radius)
                + " units " + units + " stage " + drawStage + " sun elevation sine " + Vector3.Dot(((Vector3)offset).normalized,
                    (Vector3)(star.position-body.position).normalized));
            bool newView = first || sequence == 0 || scaled != lastScaled;
            lastScaled = scaled;
            // A gap in event IDs discards history after a scene change, a
            // disabled effect, or a camera that did not render last frame.
            int gap = Time.frameCount - lastFrame;
            if (first || (gap != 1 && !(hold && gap == OnDemandRendering.renderFrameInterval))) ++sequence;
            if (show) { cameraAltitude=offset.magnitude-body.Radius; cameraFov=cam.fieldOfView; }
            lastFrame = Time.frameCount;
            ++sequence;
            if (useWeather)
            {
                Quaternion world = Quaternion.Inverse(basis);
                GeographicColumn(0,body,world * Vector3.right);
                GeographicColumn(1,body,world * Vector3.up);
                GeographicColumn(2,body,world * Vector3.forward);
                if (newView)
                {
                    Vector3 n = new Vector3(frame[0],frame[1],frame[2]).normalized;
                    double x = n.x*axes[0]+n.y*axes[1]+n.z*axes[2];
                    double y = n.x*axes[4]+n.y*axes[5]+n.z*axes[6];
                    double z = n.x*axes[8]+n.y*axes[9]+n.z*axes[10];
                    Debug.Log(Prefix + "Body latitude " + Math.Atan2(y,Math.Sqrt(x*x+z*z))*180/Math.PI
                        + " longitude " + Math.Atan2(z,x)*180/Math.PI
                        + " weather offset " + profile.weatherLongitude + " KSP " + body.GetLatitude(position) + " " + body.GetLongitude(position));
                }
                // Session-only diagnostic. SetWeather restores the configured
                // view each frame, including after switching to another body.
                if (semanticMap && earthReplay) frame[27]=6;
                else if (rayView!=0 && earthReplay && !scaled && scene==GameScenes.FLIGHT)
                    frame[27]=7+rayView;
                SubmitWeather(time,body.GetInstanceID());
            }
            else Native.Submit(sequence,frame);
            bool overlays=scaled && profile.stage==0;
            Attach(cam,scene==GameScenes.FLIGHT && !scaled,drawStage,overlays);
            if (overlays && offset.magnitude-body.Radius>auroraAltitude && body.scaledBody!=null)
                QueueAurora(cam,body.scaledBody.transform);
        }

        void SetWeather(double time,bool scaled,bool hold)
        {
            frame[20] = profile.bottom; frame[21] = profile.top;
            frame[22] = profile.cover; frame[23] = profile.extinction;
            frame[24] = profile.scale; frame[25] = profile.steps;
            bool staticReplay = earthReady && earthReplay && !earthReplayV2 && profile.earthWeather;
            frame[26] = (profile.wind == 0 || staticReplay) ? 0 : (float)((time % 21600) * (2 * Math.PI / 21600));
            frame[27] = profile.diagnostics;
            // A negative divisor requests paused image reuse.
            frame[28] = scaled ? profile.mapDivisor : hold ? -profile.divisor : profile.divisor;
            frame[29] = QualitySettings.activeColorSpace == ColorSpace.Linear ? 1 : 0;
            frame[30] = profile.haze;
            frame[31] = profile.stormTop;
            frame[32] = profile.shafts;
            frame[33] = profile.shine;
            frame[34] = profile.sunlightProbes;
            frame[35] = profile.cameraTermination;
            if (screenshot)
            {
                // Override only the outgoing frame. The profile and any edits
                // in the toolbar stay untouched. Positive divisor skips pause reuse.
                frame[25] = 160;
                frame[28] = 1;
                frame[34] = 32; // Reserved for direct lighting on this frame.
                frame[35] = Mathf.Min(profile.cameraTermination, .012f);
            }
        }

        CommandBuffer flarePass;
        RenderTexture extinction;
        Camera flareCamera;
        float nextFlareSearch;
        bool flareAttached;

        static MonoBehaviour SunHook(Camera cam, out MonoBehaviour flare)
        {
            foreach (MonoBehaviour hook in cam.GetComponents<MonoBehaviour>())
            {
                if (hook==null || !hook.isActiveAndEnabled ||
                    hook.GetType().FullName!="Scatterer.SunflareCameraHook") continue;
                var field=hook.GetType().GetField("flare");
                flare=field==null ? null : field.GetValue(hook) as MonoBehaviour;
                if (flare==null) continue;
                var source=flare.GetType().GetField("source");
                if (source!=null && (source.GetValue(flare) as CelestialBody)==Planetarium.fetch.Sun)
                    return hook;
            }
            flare=null;
            return null;
        }

        MonoBehaviour mapHook;
        MeshRenderer mapRenderer;
        MeshFilter mapFilter;
        Camera mapCamera, suppressedCamera;
        CommandBuffer mapPass;
        bool mapFlareLogged, auroraLogged, mapPassAttached;
        double auroraAltitude=double.PositiveInfinity;
        MeshRenderer auroraRenderer, queuedAurora, queuedFlare;
        MeshFilter auroraFilter;
        MaterialPropertyBlock auroraProperties;

        // RSSVE supplies a luminous EVE 2D layer. Use the patched altitude so
        // observers below it still see clouds in front of the aurora.
        static double EarthAuroraAltitude()
        {
            foreach (ConfigNode group in GameDatabase.Instance.GetConfigNodes("EVE_CLOUDS"))
                foreach (ConfigNode layer in group.GetNodes("OBJECT"))
                {
                    double altitude;
                    if (layer.GetValue("name")=="EarthAurorasBase" && layer.GetValue("body")=="Earth" &&
                        layer.HasNode("layer2D") && double.TryParse(layer.GetValue("altitude"),
                        NumberStyles.Float,CultureInfo.InvariantCulture,out altitude) && altitude>0)
                        return altitude;
                }
            return double.PositiveInfinity;
        }

        float nextMapSearch;

        // RSSVE can cover the entire globe during transparency. Leave clouds
        // after that pass and defer individual foreground meshes. The Sun hook
        // still updates the material before rendering and clears it afterwards.
        void FindMapFlare(Camera cam)
        {
            if (mapCamera!=cam || Time.realtimeSinceStartup>=nextMapSearch)
            {
                mapCamera=cam;
                nextMapSearch=Time.realtimeSinceStartup+2;
                MonoBehaviour flare;
                mapHook=SunHook(cam,out flare);
                var field=flare==null ? null : flare.GetType().GetField("sunflareGameObject",
                    System.Reflection.BindingFlags.Instance | System.Reflection.BindingFlags.Public |
                    System.Reflection.BindingFlags.NonPublic);
                var obj=field==null ? null : field.GetValue(flare) as GameObject;
                mapRenderer=obj==null ? null : obj.GetComponent<MeshRenderer>();
                mapFilter=obj==null ? null : obj.GetComponent<MeshFilter>();
            }
        }

        // EVE reparents its sphere between local and scaled space. Look only
        // under this body's scaled transform, never the same-named PQS object.
        void QueueAurora(Camera cam,Transform planet)
        {
            if (auroraRenderer==null || auroraRenderer.transform.parent!=planet)
            {
                Transform shell=planet.Find("EVE Clouds: EarthAurorasBase");
                if (shell==null) return;
                auroraRenderer=shell.GetComponent<MeshRenderer>();
                auroraFilter=shell.GetComponent<MeshFilter>();
            }
            queuedAurora=SuppressMapMesh(cam,auroraRenderer,auroraFilter);
        }

        MeshRenderer SuppressMapMesh(Camera cam,MeshRenderer renderer,MeshFilter filter)
        {
            if (renderer==null || !renderer.enabled || !renderer.gameObject.activeInHierarchy ||
                (cam.cullingMask & (1<<renderer.gameObject.layer))==0 || filter==null ||
                filter.sharedMesh==null || filter.sharedMesh.subMeshCount!=1 ||
                renderer.sharedMaterial==null) return null;
            suppressedCamera=cam;
            renderer.enabled=false;
            return renderer;
        }

        // Record after the camera hooks have updated the materials. The
        // native cloud buffer is already attached at this same camera event.
        void DrawMapOverlays(Camera cam)
        {
            if (suppressedCamera!=cam || mapPassAttached) return;
            if (mapPass==null) mapPass=new CommandBuffer { name="ASVC / scaled aurora and Sun flare" };
            mapPass.Clear();
            mapPass.SetRenderTarget(BuiltinRenderTextureType.CameraTarget);
            if (queuedAurora!=null && auroraFilter!=null)
            {
                if (auroraProperties==null) auroraProperties=new MaterialPropertyBlock();
                queuedAurora.GetPropertyBlock(auroraProperties);
                mapPass.DrawMesh(auroraFilter.sharedMesh,queuedAurora.localToWorldMatrix,
                    queuedAurora.sharedMaterial,0,-1,auroraProperties);
                if (!auroraLogged)
                {
                    Debug.Log(Prefix+"EarthAurorasBase queued after clouds, original queue "+
                        queuedAurora.sharedMaterial.renderQueue);
                    auroraLogged=true;
                }
            }
            if (queuedFlare!=null && mapFilter!=null)
            {
                mapPass.DrawMesh(mapFilter.sharedMesh,queuedFlare.localToWorldMatrix,queuedFlare.sharedMaterial);
                if (!mapFlareLogged)
                {
                    Debug.Log(Prefix+"Scaled Sun flare queued after clouds");
                    mapFlareLogged=true;
                }
            }
            cam.AddCommandBuffer(CameraEvent.AfterForwardAlpha,mapPass);
            mapPassAttached=true;
        }

        void RestoreMapOverlays(Camera cam)
        {
            if (ReferenceEquals(suppressedCamera,null) || suppressedCamera!=cam) return;
            if (queuedAurora!=null) queuedAurora.enabled=true;
            if (queuedFlare!=null) queuedFlare.enabled=true;
            queuedAurora=queuedFlare=null;
            if (cam!=null && mapPassAttached) cam.RemoveCommandBuffer(CameraEvent.AfterForwardAlpha,mapPass);
            mapPassAttached=false;
            suppressedCamera=null;
        }

        // Scatterer clears this per-camera target after rendering. Its
        // public hook is optional, so stock games need no Scatterer DLL.
        void PrepareFlare(Camera cam)
        {
            if (flareCamera!=cam || Time.realtimeSinceStartup>=nextFlareSearch)
            {
                flareCamera=cam;
                nextFlareSearch=Time.realtimeSinceStartup+2;
                MonoBehaviour flare;
                SunHook(cam,out flare);
                var map=flare==null ? null : flare.GetType().GetField("extinctionTexture");
                RenderTexture found=map==null ? null : map.GetValue(flare) as RenderTexture;
                if (!ReferenceEquals(found,extinction))
                {
                    ReleaseFlare();
                    if (found!=null && found.width==4 && found.height==4 && found.IsCreated() &&
                        Native.BindFlare(found.GetNativeTexturePtr())!=0) extinction=found;
                }
            }
            if (extinction==null || !extinction.IsCreated()) return;
            if (flarePass==null) flarePass=new CommandBuffer { name="ASVC / solar extinction" };
            flarePass.Clear();
            flarePass.IssuePluginEvent(render,~sequence);
            cam.AddCommandBuffer(CameraEvent.BeforeForwardAlpha,flarePass);
            flareAttached=true;
        }

        void ReleaseFlare()
        {
            if (!ReferenceEquals(extinction,null)) Native.BindFlare(IntPtr.Zero);
            extinction=null;
        }

        void Attach(Camera cam,bool flight,CameraEvent drawStage,bool mapFlare=false)
        {
            if (attached != null) Detach(attached);
            buffer.Clear();
            if (flight && profile.diagnostics==0 && drawStage!=CameraEvent.AfterSkybox)
                PrepareFlare(cam);
            else ReleaseFlare();
            if (flight && drawStage!=CameraEvent.AfterSkybox) CaptureExhaust(cam);
            buffer.SetRenderTarget(BuiltinRenderTextureType.CameraTarget);
            buffer.IssuePluginEvent(render, sequence);
            if (mapFlare && mapHook!=null && mapHook.isActiveAndEnabled)
                queuedFlare=SuppressMapMesh(cam,mapRenderer,mapFilter);
            stage = drawStage;
            cam.AddCommandBuffer(stage, buffer);
            attached = cam;
        }

        void Detach(Camera cam)
        {
            if (attached != cam) return;
            RestoreMapOverlays(cam);
            if (cam != null) cam.RemoveCommandBuffer(stage, buffer);
            if (flareAttached && cam!=null) cam.RemoveCommandBuffer(CameraEvent.BeforeForwardAlpha,flarePass);
            flareAttached=false;
            attached = null;
        }

        void OnDestroy()
        {
            if (button!=null && ApplicationLauncher.Instance!=null)
                ApplicationLauncher.Instance.RemoveModApplication(button);
            if (icon!=null) Destroy(icon);
            Camera.onPreCull -= Prepare;
            Camera.onPreRender -= DrawMapOverlays;
            Camera.onPostRender -= RestoreMapOverlays;
            if (attached != null) Detach(attached);
            if (buffer != null) buffer.Release();
            if (flarePass!=null) flarePass.Release();
            if (mapPass!=null) mapPass.Release();
            ReleaseFlare();
            ReleaseExhaust();
        }
    }
}
