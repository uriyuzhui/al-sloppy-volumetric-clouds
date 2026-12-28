using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using UnityEngine;
using UnityEngine.EventSystems;
using UnityEngine.Rendering;
using KSP.UI.Screens;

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

        internal delegate int FlareProc(IntPtr texture);
        internal static FlareProc BindFlare;
        internal delegate int ExhaustProc(int id, IntPtr texture);
        internal static ExhaustProc SubmitExhaust;
        internal delegate int ParticleProc(int id, IntPtr black, IntPtr white);
        internal static ParticleProc SubmitParticles;
        [StructLayout(LayoutKind.Sequential)]
        internal struct StockParticle
        {
            public Vector4 center, color, axes;
        }
        internal delegate int StockProc(int id, [In] StockParticle[] data,int count,IntPtr smoke,IntPtr fire);
        internal static StockProc SubmitStockParticles;
        internal delegate void CompileProgress(int index, int total);
        internal delegate int PrepareProc([MarshalAs(UnmanagedType.LPUTF8Str)] string shader, CompileProgress progress);
        internal static PrepareProc PrepareReplayShaders;
        internal delegate int ReloadProc([MarshalAs(UnmanagedType.LPUTF8Str)] string shader);
        internal delegate IntPtr SetupEarthFileProc(IntPtr texture, byte[] noise,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string shader, [MarshalAs(UnmanagedType.LPUTF8Str)] string path);
        internal delegate int OrbitDetailProc(float[] edges, int count);
        internal static OrbitDetailProc SetOrbitDetail;
        internal delegate void SubmitEarthProc(int id, float[] values, double time, ulong seed, int body, float[] axes);
        internal delegate void SubmitJitterProc(int id, float jx, float jy);
        internal delegate void StatusProc(StringBuilder result, int length);
        internal static ReloadProc Reload;
        internal static SetupEarthFileProc SetupEarthFile;
        internal static SubmitEarthProc SubmitEarth;
        internal static SubmitJitterProc SubmitJitter;
        internal static StatusProc Status;

        static T Bind<T>(IntPtr dll, string name) where T : class
        {
            return Marshal.GetDelegateForFunctionPointer(GetProcAddress(dll, name), typeof(T)) as T;
        }

        internal static void Load(string path)
        {
            IntPtr dll = LoadLibraryW(path);
            if (dll == IntPtr.Zero) throw new IOException("Could not load " + path);
            PrepareReplayShaders = Bind<PrepareProc>(dll,"PrepareReplayShaders");
            Reload = Bind<ReloadProc>(dll,"Reload");
            BindFlare = Bind<FlareProc>(dll,"BindFlare");
            SubmitExhaust = Bind<ExhaustProc>(dll,"SubmitExhaust");
            SubmitParticles = Bind<ParticleProc>(dll,"SubmitParticles");
            if (GetProcAddress(dll,"SubmitStockParticles")!=IntPtr.Zero)
                SubmitStockParticles=Bind<StockProc>(dll,"SubmitStockParticles");
            SetupEarthFile = Bind<SetupEarthFileProc>(dll,"SetupEarthFile");
            SetOrbitDetail = Bind<OrbitDetailProc>(dll,"SetOrbitDetail");
            SubmitEarth = Bind<SubmitEarthProc>(dll,"SubmitEarth");
            SubmitJitter = Bind<SubmitJitterProc>(dll,"SubmitJitter");
            Status = Bind<StatusProc>(dll,"Status");
        }

        internal static string Report()
        {
            var text = new StringBuilder(4096);
            Status(text, text.Capacity);
            return text.ToString();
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

    // Read once, after ModuleManager has selected the home world. Keep the exact
    // source (including experimental defines) for the handoff to the menu.
    internal sealed class Startup
    {
        internal readonly string shaderPath, configPath, archive, source;
        internal readonly DateTime shaderTime;
        internal readonly bool rss;
        internal readonly SettingsFile defaults;
        internal readonly Dictionary<string,string> data;
        internal readonly Profile profile;
        internal readonly byte[] noise;

        internal Startup()
        {
            if (SystemInfo.graphicsDeviceType != GraphicsDeviceType.Direct3D11 ||
                IntPtr.Size != 8 || !SystemInfo.usesReversedZBuffer ||
                Application.platform != RuntimePlatform.WindowsPlayer)
                throw new NotSupportedException("Requires Windows x64 D3D11 and reversed Z");
            string directory = Path.Combine(KSPUtil.ApplicationRootPath,"GameData/AlSloppyVolumetricClouds/PluginData");
            shaderPath = Path.Combine(directory,"asvc.hlsl");
            // ModuleManager selects the planet before the main menu.
            ConfigNode[] selectors = GameDatabase.Instance.GetConfigNodes("ASVC_SELECTION");
            string selected = selectors.Length == 0 ? "Kerbin" : selectors[0].GetValue("profile");
            if (selected != "Kerbin" && selected != "Earth")
                throw new InvalidDataException("Invalid ASVC_SELECTION profile");
            configPath = Path.Combine(directory,"settings.cfg");
            Debug.Log("[asvc] Selected profile " + selected);
            rss = selected == "Earth";
            Native.Load(Path.Combine(directory,"asvc64.d3d11"));
            defaults=new SettingsFile(File.ReadAllText(configPath+".default"));
            data=SettingsFile.Open(configPath,defaults,rss).WithDefaults(defaults);
            profile=new Profile(data,rss);
            shaderTime=File.GetLastWriteTimeUtc(shaderPath);
            source=Profile.ReplaySource(shaderPath,profile.replayDefines);
            noise=File.ReadAllBytes(Path.Combine(directory,"billow.raw"));
            if (noise.Length != 128*128*128*4) throw new InvalidDataException("Invalid noise size");
            archive=Path.Combine(directory,"Weather",profile.weatherFile);
            if (!File.Exists(archive) && profile.weatherFile==defaults.Values[SettingsFile.Archive])
                archive=Path.Combine(directory,"earth.bin");
            if (!File.Exists(archive)) throw new FileNotFoundException("Missing PluginData/Weather/"+profile.weatherFile);
        }
    }

    [KSPAddon(KSPAddon.Startup.Instantly, true)]
    public sealed class ShaderLoader : LoadingSystem
    {
        static Startup startup;
        static Exception failure;
        volatile bool done;
        volatile int current;
        int total, compiled;
        float started;
        int lastIndex, lastSecond;
        string title;
        bool reported;
        internal static int Recompiled { get; private set; }

        void Awake()
        {
            var screen=LoadingScreen.Instance;
            if (screen!=null) screen.loaders.Add(this);
            else Debug.LogWarning("[asvc] No loading screen. Preparing shaders at the main menu.");
        }

        public override void StartLoad()
        {
            started=Time.realtimeSinceStartup;
            try {
                startup=new Startup();
                new System.Threading.Thread(Prepare) { IsBackground=true }.Start();
            } catch (Exception ex) {
                failure=ex;
                done=true;
            }
        }

        void Prepare()
        {
            try {
                if (Native.PrepareReplayShaders(startup.source,OnCompile)==0)
                    failure=new InvalidOperationException(Native.Report());
            } catch (Exception ex) {
                failure=ex;
            } finally {
                done=true;
            }
        }

        void OnCompile(int index,int count)
        {
            ++compiled;
            total=count;
            current=index;
        }

        public override bool IsReady()
        {
            if (!done) return false;
            if (!reported && failure==null) {
                reported=true;
                Recompiled=compiled;
                string report="[asvc] "+Native.Report();
                if (compiled>0) Debug.LogWarning(report);
                else Debug.Log(report);
                Debug.Log("[asvc] Cloud shaders ready. Compiled "+compiled+" in "+
                    (Time.realtimeSinceStartup-started).ToString("F2")+" s.");
            }
            return true;
        }

        public override float ProgressFraction()
        {
            int index=current;
            return done ? 1f : index==0 ? 0f : (index-1f)/total;
        }

        public override string ProgressTitle()
        {
            int index=current;
            if (index==0) return "ASVC - Checking cloud shaders";
            int elapsed=(int)(Time.realtimeSinceStartup-started);
            if (index!=lastIndex || elapsed!=lastSecond) {
                lastIndex=index;
                lastSecond=elapsed;
                title="ASVC - Precompiled shader unavailable. Recompiling ("+index+"/"+total+", "+elapsed+"s). May take several minutes.";
            }
            return title;
        }

        internal static Startup TakeStartup()
        {
            Startup result=startup;
            startup=null;
            if (failure!=null) throw new InvalidOperationException("ASVC startup failed. "+failure.Message,failure);
            return result ?? new Startup();
        }
    }

    // IMGUI windows do not participate in Unity UI hit testing. Supply a
    // screen-space hit above the navball without locking flight controls.
    internal sealed class PanelRaycaster : BaseRaycaster
    {
        internal Sky owner;
        public override Camera eventCamera { get { return null; } }
        public override int sortOrderPriority { get { return int.MaxValue; } }

        public override void Raycast(PointerEventData data,List<RaycastResult> hits)
        {
            if (owner==null || !owner.isActiveAndEnabled || !owner.OverPanel(data.position)) return;
            hits.Add(new RaycastResult {
                gameObject=gameObject, module=this, screenPosition=data.position, index=hits.Count
            });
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
        readonly float[] menuAxes = new float[12];
        bool menuAxesReady;
        readonly HashSet<int> seen = new HashSet<int>();
        string shaderPath, configPath, status;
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
        float lastFlip = 1f;
        bool jitterLogged;
        Camera stockCamera;
        bool stockInverted;
        bool moddedSky;
        float nextPoll;
        MainMenuEnvLogic menu;
        MeshFilter globe;
        Light menuSun;
        Type menuScreenCopy;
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
            panelRaycaster=gameObject.AddComponent<PanelRaycaster>();
            panelRaycaster.owner=this;
            GameEvents.onHideUI.Add(HideUI);
            GameEvents.onShowUI.Add(ShowUI);
            GameEvents.OnMapExited.Add(ReleaseMapLock);
            GameEvents.onGameSceneLoadRequested.Add(SceneChanging);
            try
            {
                Startup startup=ShaderLoader.TakeStartup();
                shaderPath=startup.shaderPath;
                shaderTime=startup.shaderTime;
                configPath=startup.configPath;
                rss=startup.rss;
                if (rss) auroraAltitude=EarthAuroraAltitude();
                else
                {
                    // These mods can draw sky or water during the transparent pass.
                    foreach (var mod in AssemblyLoader.loadedAssemblies)
                    {
                        if (string.Equals(mod.name,"Waterfall",StringComparison.OrdinalIgnoreCase) ||
                            string.Equals(mod.name,"SmokeScreen",StringComparison.OrdinalIgnoreCase) ||
                            string.Equals(mod.name,"Kopernicus",StringComparison.OrdinalIgnoreCase))
                            moddedEffects=true;
                        if (string.Equals(mod.name,"Scatterer",StringComparison.OrdinalIgnoreCase) ||
                            string.Equals(mod.name,"EVEManager",StringComparison.OrdinalIgnoreCase))
                            moddedSky=true;
                    }
                }
                defaults=startup.defaults;
                InstallProfile(startup.data,startup.profile);
                startupDefines=profile.replayDefines;
                startupFile=profile.weatherFile;
                IntPtr anchor=Texture2D.whiteTexture.GetNativeTexturePtr();
                render=Native.SetupEarthFile(anchor,startup.noise,startup.source,startup.archive);
                if (render == IntPtr.Zero) throw new InvalidOperationException(Native.Report());
                buffer = new CommandBuffer { name = "asvc / home world" };
                Camera.onPreCull += Prepare;
                Camera.onPreRender += DrawMapOverlays;
                Camera.onPostRender += FinishCamera;
                Debug.Log(Prefix + "Ready. Color space " + QualitySettings.activeColorSpace);
                if (ShaderLoader.Recompiled>0 && ScreenMessages.Instance!=null)
                    ScreenMessages.PostScreenMessage("ASVC cloud shaders ready. Recompiled "+
                        ShaderLoader.Recompiled+" locally.",6f,ScreenMessageStyle.UPPER_CENTER);
            }
            catch (Exception ex) {
                startupError="Clouds unavailable. Check settings.cfg and the bundled ERA5 file, then restart KSP.\n"+ex.Message;
                Debug.LogError(Prefix+ex);
            }
        }

        string startupDefines, startupFile, startupError;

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
            ReleaseMapLock();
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
            EnsureToolbar();
            if (show) UpdateMapLock();
            if (startupError!=null) return;
            UpdateScreenshot();
            if (emission != null && Time.realtimeSinceStartup-lastExhaust>2) ReleaseExhaust();
            if (backdrop != null && Time.realtimeSinceStartup-lastParticles>2) ReleaseBackdrop();
            if (Time.realtimeSinceStartup < nextPoll) return;
            nextPoll = Time.realtimeSinceStartup + 1;
            try
            {
                DateTime time = File.GetLastWriteTimeUtc(shaderPath);
                if (time != shaderTime)
                {
                    shaderTime = time;
                    if (Native.Reload(Profile.ReplaySource(shaderPath,startupDefines)) == 0)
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

        PanelRaycaster panelRaycaster;
        ApplicationLauncherButton button;
        Texture2D icon;
        Texture2D probeScale;
        bool show, uiHidden;
        int debugView;
        static readonly string[] DebugViews={"Normal","Regions","Fresh rays","Probe count"};
        Rect panel = new Rect(120,95,480,490);
        Vector2 scroll;
        string notice = "";
        SettingsFile defaults;
        Dictionary<string,string> original, values;
        readonly HashSet<string> expanded=new HashSet<string>{"QUALITY"};
        static readonly string[] Groups={"QUALITY","GENERAL","CLOUD","WEATHER","APPEARANCE","PLANET","ORBIT_DETAIL","EXPERIMENTAL","DEBUG"};

        void InstallProfile(Dictionary<string,string> data,Profile next)
        {
            if (Native.SetOrbitDetail(next.orbitDetail,next.orbitDetail.Length)==0)
                throw new InvalidOperationException("Invalid orbit or cloud settings");
            original=data;
            values=new Dictionary<string,string>(data);
            Activate(next);
        }

        void Activate(Profile next)
        {
            if (profile!=null && profile.preset!=next.preset) ++sequence;
            if (profile!=null && profile.depthAwareExhaust!=next.depthAwareExhaust)
                nextPlumeSearch=0;
            profile=next;
            active=next.preset!="NONE";
        }

        void SelectPreset(string preset)
        {
            // Preview immediately with applied values. Keep unsaved edits per preset.
            var data=new Dictionary<string,string>(original);
            data[SettingsFile.Selection]=preset;
            try {
                Activate(new Profile(data,rss));
                values[SettingsFile.Selection]=preset;
                notice="";
            } catch (Exception e) { notice=e.Message; }
        }

        void ReloadPanel()
        {
            try {
                Dictionary<string,string> data;
                Profile next=defaults.Apply(configPath,original,values,rss,out data);
                InstallProfile(data,next);
                notice=profile.replayDefines!=startupDefines || profile.weatherFile!=startupFile ?
                    "Saved. Restart KSP for weather or shader changes." : "Settings applied.";
                Debug.Log(Prefix+notice);
            } catch (Exception e) { notice="Apply failed. "+e.Message; }
        }

        // Share pending edits with the full settings groups. Preserve typed precision
        // and incomplete numeric input until the user moves the slider or applies.
        void CloudControl(string label,string key,float min,float max,string format)
        {
            string text=values[key];
            float current;
            if (!float.TryParse(text,NumberStyles.Float,CultureInfo.InvariantCulture,out current) ||
                float.IsNaN(current)) current=min;
            current=Mathf.Clamp(current,min,max);
            GUILayout.BeginHorizontal();
            GUILayout.Label(label+(text!=original[key] ? " *" : ""),GUILayout.Width(145));
            float next=GUILayout.HorizontalSlider(current,min,max,GUILayout.Width(163));
            if (next!=current) text=next.ToString(format,CultureInfo.InvariantCulture);
            values[key]=GUILayout.TextField(text,32,GUILayout.Width(85));
            GUILayout.EndHorizontal();
        }

        void DrawClouds()
        {
            string planet=rss ? "EARTH/" : "KERBIN/";
            GUILayout.Label("All cloud types   /   All planets");
            CloudControl("Edge width scale","CLOUDS/edgeWidthScale",0,10,"0.00");
            CloudControl("Frequency scale","CLOUDS/frequencyScale",0,10,"0.00");
            GUILayout.Label("Cumulus noise   /   All planets");
            CloudControl("Noise frequency","CLOUDS/noiseFrequency",.001f,.5f,"0.000");
            CloudControl("Edge width","CLOUDS/edgeWidth",.001f,.3f,"0.000");
            GUILayout.Label(rss ? "Earth" : "Kerbin");
            CloudControl("Cloud scale",planet+"cloudScale",.1f,10,"0.00");
            CloudControl("Extinction",planet+"extinction",0,.02f,"0.00000");
            GUILayout.Label("All planets");
            CloudControl("Overcast closure","APPEARANCE/overcastClosure",0,1,"0.00");
            CloudControl("Horizon fade","APPEARANCE/horizonFade",0,1,"0.00");
            CloudControl("Ground shadows","APPEARANCE/shadows",0,1,"0.00");
            if (!active) return;
            string quality="QUALITY/"+profile.preset+"/";
            GUILayout.Label("Flight sampling   /   "+profile.preset);
            CloudControl("Ray steps",quality+"steps",16,192,"0");
            CloudControl("Sunlight probes",quality+"sunlightProbes",1,profile.preset=="ULTRA" ? 32 : 15,"0");
            CloudControl("Ray cutoff",quality+"cameraTermination",.001f,.1f,"0.000");
        }

        void DrawSettings()
        {
            foreach (string group in Groups) {
                string section=group=="PLANET" ? (rss ? "EARTH" : "KERBIN") : group;
                string prefix=section+"/";
                if (group=="QUALITY") {
                    if (!active) continue;
                    prefix+=profile.preset+"/";
                }
                bool open=expanded.Contains(group);
                string label=section.Replace('_',' ')+(group=="EXPERIMENTAL" ? " (restart KSP)" : "");
                if (GUILayout.Button((open ? "- " : "+ ")+label)) {
                    if (open) expanded.Remove(group); else expanded.Add(group);
                }
                if (!open) continue;
                if (group=="CLOUD") {
                    DrawClouds();
                    continue;
                }
                foreach (string key in defaults.Keys) {
                    if (!key.StartsWith(prefix,StringComparison.Ordinal)) continue;
                    GUILayout.BeginHorizontal();
                    GUILayout.Label(key.Substring(prefix.Length)+(values[key]!=original[key] ? " *" : ""),GUILayout.Width(185));
                    values[key]=GUILayout.TextField(values[key],key==SettingsFile.Archive ? 180 : 32,GUILayout.Width(222));
                    GUILayout.EndHorizontal();
                }
            }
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
                },ClosePanel,null,null,null,null,
                ApplicationLauncher.AppScenes.FLIGHT | ApplicationLauncher.AppScenes.MAPVIEW |
                ApplicationLauncher.AppScenes.SPACECENTER | ApplicationLauncher.AppScenes.TRACKSTATION,icon);
        }

        // F2 only suppresses presentation. Keep the launcher toggle, edits
        // and diagnostic selections intact, and let F1 run normally.
        void HideUI() { uiHidden=true; ReleaseMapLock(); }
        void ShowUI() { uiHidden=false; }
        float Diagnostics { get { return uiHidden ? 0 : profile.diagnostics; } }

        const string MapLock = "ASVC.Settings.Map";
        bool PanelVisible { get { return show && !uiHidden && button!=null; } }
        int panelClosedFrame = -1;

        internal bool OverPanel(Vector2 pointer)
        {
            // IMGUI can close before the EventSystem processes the same click.
            return (PanelVisible || panelClosedFrame==Time.frameCount) &&
                panel.Contains(new Vector2(pointer.x,Screen.height-pointer.y));
        }

        void ReleaseMapLock() { InputLockManager.RemoveControlLock(MapLock); }

        void UpdateMapLock()
        {
            // KSP map nodes check MAP_UI on pointer down and up, before
            // IMGUI handles the click. Leave map toggling and flight controls alone.
            bool over=Application.isFocused &&
                (HighLogic.LoadedScene==GameScenes.TRACKSTATION ||
                 (HighLogic.LoadedScene==GameScenes.FLIGHT && MapView.MapIsEnabled)) &&
                OverPanel(Input.mousePosition);
            if (over==(InputLockManager.GetControlLock(MapLock)!=ControlTypes.None)) return;
            if (over) InputLockManager.SetControlLock(ControlTypes.MAP_UI,MapLock);
            else ReleaseMapLock();
        }

        void ClosePanel()
        {
            show=false;
            ReleaseMapLock();
        }

        void SceneChanging(GameScenes scene)
        {
            ClosePanel();
            if (button!=null) button.SetFalse(false);
        }

        void OnGUI()
        {
            if (!PanelVisible) return;
            panel.height=Mathf.Min(665,Screen.height-20);
            panel.x=Mathf.Clamp(panel.x,0,Mathf.Max(0,Screen.width-panel.width));
            panel.y=Mathf.Clamp(panel.y,0,Mathf.Max(0,Screen.height-panel.height));
            panel=GUILayout.Window(GetInstanceID(),panel,DrawPanel,"ASVC   /   "+(rss ? "Earth" : "Kerbin"));
        }

        void DrawProbeScale()
        {
            if (probeScale==null) {
                // Match the 16-probe Plasma stops in asvc.hlsl.
                int[] stops={0x0d0887,0x4c02a1,0x7e03a8,0xaa2395,0xcc4778,0xe66c5c,0xf89540,0xfdc427,0xf0f921};
                probeScale=new Texture2D(129,1,TextureFormat.RGBA32,false);
                probeScale.wrapMode=TextureWrapMode.Clamp;
                Color[] colors=new Color[stops.Length];
                for (int i=0;i<stops.Length;i++) {
                    int c=stops[i];
                    colors[i]=new Color32((byte)(c>>16),(byte)(c>>8),(byte)c,255);
                }
                for (int x=0;x<probeScale.width;x++) {
                    int i=Math.Min(x/16,stops.Length-2);
                    probeScale.SetPixel(x,0,Color.Lerp(colors[i],colors[i+1],x/16f-i));
                }
                probeScale.Apply(false,true);
            }
            GUILayout.Label("Flight   Camera probes per ray   Dark = zero");
            Rect bar=GUILayoutUtility.GetRect(1,12,GUILayout.ExpandWidth(true));
            GUI.DrawTexture(bar,probeScale);
            Rect labels=GUILayoutUtility.GetRect(1,20,GUILayout.ExpandWidth(true));
            for (int i=0;i<=4;i++) {
                string label=i==4 ? "128+" : (32*i).ToString();
                float width=GUI.skin.label.CalcSize(new GUIContent(label)).x;
                float x=Mathf.Clamp(bar.x+bar.width*i/4-width/2,bar.x,bar.xMax-width);
                GUI.Label(new Rect(x,labels.y,width,labels.height),label);
            }
        }

        void DrawPanel(int id)
        {
            if (startupError!=null) {
                GUILayout.Label(startupError);
                if (GUILayout.Button("Close")) button.SetFalse(false);
                GUI.DragWindow();
                return;
            }
            GUILayout.Label("Quality"+(profile.preset!=original[SettingsFile.Selection] ? " *" : "")+"     Select NONE to turn off clouds");
            int current=Array.IndexOf(SettingsFile.Presets,profile.preset);
            int choice=GUILayout.Toolbar(current,SettingsFile.Presets);
            if (choice!=current && choice>=0) SelectPreset(SettingsFile.Presets[choice]);
            highQualityScreenshots=GUILayout.Toggle(highQualityScreenshots,"High-quality F1 screenshot");
            if (active) {
                debugView=GUILayout.Toolbar(debugView,DebugViews);
                switch (debugView) {
                    case 0: GUILayout.Label("Divisor 1 = full resolution. Switches use 0 or 1."); break;
                    case 1:
                        GUILayout.Label("Dark = clear    Blue = few    Green = scattered");
                        GUILayout.Label("Orange = broken    White = overcast");
                        break;
                    case 2: GUILayout.Label("Flight   Green = traced now   Dark = reused"); break;
                    case 3: DrawProbeScale(); break;
                }
            }
            float reserved = 32 + (active ? (debugView==1 ? 354 : debugView==3 ? 375 : 336) : 300);
            scroll=GUILayout.BeginScrollView(scroll,GUILayout.Height(Mathf.Max(40,panel.height-reserved)));
            DrawSettings();
            GUILayout.EndScrollView();
            GUILayout.Label(notice=="" ? "Apply saves starred edits and reloads settings." : notice);
            GUILayout.BeginHorizontal();
            if (GUILayout.Button("Discard edits")) {
                values=new Dictionary<string,string>(original);
                SelectPreset(original[SettingsFile.Selection]);
            }
            if (GUILayout.Button("Apply (Reload)")) ReloadPanel();
            if (GUILayout.Button("Close")) {
                panelClosedFrame=Time.frameCount;
                ClosePanel();
                button.SetFalse(false);
            }
            GUILayout.EndHorizontal();
            GUILayout.Box(stats, GUILayout.Width(450), GUILayout.Height(100));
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
        void SubmitWeather(double time,int bodyId,float warpRate = 0)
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
            // Replay supplies its own integration bounds. Negative layer.x
            // carries the orbit atlas divisor selected by KSP's warp rate.
            frame[20]=-profile.WarpDivisor(warpRate);
            // Tag the unused upper bound so old positive heights keep the default.
            frame[21]=-1f-profile.lowAltitudeOpticalDepth;
            // Negative values distinguish replay closure from old clients'
            // nonnegative procedural coverage without changing the frame ABI.
            frame[22]=-1f-profile.overcastClosure;
            // Replay derives phase from UT. Use the otherwise unused
            // phase slot to signal a fade (including zero) to the renderer.
            frame[26]=-(profile.horizonScattering ? 10f : 12f)-profile.horizonFade;
            time*=profile.replaySpeed;
            Native.SubmitEarth(sequence,frame,time,0,bodyId,axes);
        }

        static Type SolScreenCopyType()
        {
            foreach (var config in GameDatabase.Instance.GetConfigs("Scatterer_planetsList"))
            {
                if (config.parent==null || !config.parent.url.StartsWith("Sol-Visuals/",StringComparison.OrdinalIgnoreCase))
                    continue;
                foreach (var mod in AssemblyLoader.loadedAssemblies)
                    if (string.Equals(mod.name,"scatterer",StringComparison.OrdinalIgnoreCase))
                        return mod.assembly.GetType("Scatterer.ScreenCopyCommandBuffer",false);
            }
            return null;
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
                menuScreenCopy = rss ? SolScreenCopyType() : null;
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
            SetWeather(true,false);
            // Scatterer adds its camera hook after the first menu frames.
            // Sol's scaled atmosphere samples a copy taken at AfterImageEffectsOpaque.
            // Include clouds in that copy, still ahead of transparent submenu labels.
            Behaviour copy = menuScreenCopy==null ? null : cam.GetComponent(menuScreenCopy) as Behaviour;
            CameraEvent menuStage = copy!=null && copy.isActiveAndEnabled ?
                CameraEvent.BeforeImageEffectsOpaque : CameraEvent.BeforeForwardAlpha;
            if (seen.Add(cam.GetInstanceID()) || stage!=menuStage)
                Debug.Log(Prefix+"Menu globe "+planet.name+" camera "+cam.name+" radius "+radius
                    +" stage "+menuStage);
            ++sequence;
            Array.Copy(menuAxes,axes,12);
            SubmitWeather(0.0,globe.GetInstanceID());
            Attach(cam,false,menuStage);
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
            Debug.Log(Prefix+"Foreground "+state+", draws "+(particleCamera!=null ? suppressedStock.Count : draws.Count));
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

        const float LocalEffectRangeSq = 512f*512f;

        // Replay only local effects, never arbitrary transparent scene meshes
        // (Scatterer sky, ocean, flare, glass or screen-space distortion).
        bool QueueEffect(Camera cam,Renderer mesh)
        {
            if (mesh==null || !mesh.enabled || mesh.forceRenderingOff || !mesh.gameObject.activeInHierarchy ||
                (cam.cullingMask & (1 << mesh.gameObject.layer))==0 || !queued.Add(mesh)) return false;
            var particles=mesh as ParticleSystemRenderer;
            var trail=mesh as TrailRenderer;
            bool local=particles!=null || trail!=null;
            Bounds bounds=mesh.bounds;
            float distance=(bounds.center-cam.transform.position).sqrMagnitude;
            if (local)
            {
                // Without per-particle depth, distant effects may be behind a bank.
                if (distance>LocalEffectRangeSq || (trail!=null && trail.positionCount<2)) return false;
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

        void RefreshPlumes(Vessel vessel)
        {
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
                if (UseStockDepth) CacheStockEmitters();
            }
        }

        // Preserve Unity's own simulation. Only take over the camera-facing
        // billboards with the two supported stock blend conventions.
        sealed class StockEmitter
        {
            public ParticleSystemRenderer mesh;
            public ParticleSystem system;
            public Material material;
            public bool fire;
        }
        // GetNativeTexturePtr synchronizes the render thread. Cache once per
        // stock texture, even when vessel discovery refreshes the emitter list.
        sealed class StockTexture
        {
            Texture texture;
            IntPtr pointer;
            public IntPtr Get(Texture next)
            {
                if (texture!=next || pointer==IntPtr.Zero) {
                    texture=next;
                    pointer=next.GetNativeTexturePtr();
                }
                return pointer;
            }
        }
        readonly StockTexture flameTexture=new StockTexture(), smokeTexture=new StockTexture();
        readonly List<StockEmitter> emitters=new List<StockEmitter>();
        readonly List<ParticleSystemRenderer> suppressedStock=new List<ParticleSystemRenderer>();
        Camera particleCamera;
        ParticleSystem.Particle[] scratch;
        Native.StockParticle[] instances;
        float[] sortKeys;
        bool moddedEffects;
        // Earth explicitly opts into stock materials while keeping its original draw stage.
        bool UseStockDepth { get { return profile.depthAwareExhaust && (rss || (!moddedSky && !moddedEffects)); } }

        void CacheStockEmitters()
        {
            emitters.Clear();
            foreach (Renderer item in plumes)
            {
                var mesh=item as ParticleSystemRenderer;
                if (mesh==null || mesh.renderMode!=ParticleSystemRenderMode.Billboard ||
                    mesh.alignment!=ParticleSystemRenderSpace.View) continue;
                var mat=mesh.sharedMaterial;
                var ps=mesh.GetComponent<ParticleSystem>();
                if (ps==null || mat==null || mat.shader==null || !mat.HasProperty("_TintColor") ||
                    ps.textureSheetAnimation.enabled || ps.trails.enabled) continue;
                string shader=mat.shader.name;
                bool fire=shader=="Legacy Shaders/Particles/Additive";
                if (fire ? !mesh.name.StartsWith("fx_exhaust",StringComparison.Ordinal) :
                    shader!="Legacy Shaders/Particles/Alpha Blended" ||
                    !mesh.name.StartsWith("fx_smokeTrail",StringComparison.Ordinal)) continue;
                emitters.Add(new StockEmitter { mesh=mesh, system=ps, material=mat, fire=fire });
            }
        }

        bool SubmitStock(Camera cam,float flip,float tan)
        {
            RefreshPlumes(FlightGlobals.ActiveVessel);
            if (emitters.Count==0) return false;
            if (instances==null) {
                instances=new Native.StockParticle[4096];
                sortKeys=new float[instances.Length];
                scratch=new ParticleSystem.Particle[instances.Length];
            }
            int count=0;
            IntPtr smoke=IntPtr.Zero, fire=IntPtr.Zero;
            var origin=cam.transform.position;
            var inverse=Quaternion.Inverse(cam.transform.rotation);
            float horizontal=tan*cam.aspect;
            suppressedStock.Clear();
            foreach (var e in emitters)
            {
                var ps=e.system;
                var mesh=e.mesh;
                if (mesh==null || !mesh.enabled || mesh.forceRenderingOff || !mesh.gameObject.activeInHierarchy ||
                    (cam.cullingMask & (1<<mesh.gameObject.layer))==0 || ps==null || ps.particleCount==0) continue;
                if (ps.particleCount>scratch.Length || e.material==null || mesh.sharedMaterial!=e.material) return false;
                var main=ps.main;
                bool local=main.simulationSpace==ParticleSystemSimulationSpace.Local;
                if (!local && main.simulationSpace!=ParticleSystemSimulationSpace.World) return false;
                var transformToWorld=ps.transform.localToWorldMatrix;
                Color tint=e.material.GetColor("_TintColor")*2f;
                int first=count, n=ps.GetParticles(scratch);
                float maxSize=2*tan*mesh.maxParticleSize;
                for (int j=0;j<n;j++)
                {
                    var particle=scratch[j];
                    Vector3 pos=particle.position;
                    if (local) pos=transformToWorld.MultiplyPoint3x4(pos);
                    Vector3 q=inverse*(pos-origin);
                    if (q.z<=cam.nearClipPlane || q.z>=cam.farClipPlane) continue;
                    float size=Mathf.Min(particle.GetCurrentSize(ps),q.z*maxSize);
                    if (Mathf.Abs(q.x)>q.z*horizontal+size || Mathf.Abs(q.y)>q.z*tan+size) continue;
                    Color color=(Color)particle.GetCurrentColor(ps)*tint;
                    if (color.a<=0 || size<=0) continue;
                    if (count==instances.Length) return false;
                    float angle=particle.rotation*Mathf.Deg2Rad;
                    sortKeys[count]=-q.z;
                    instances[count++]=new Native.StockParticle {
                        center=new Vector4(q.x,q.y*flip,q.z,size), color=color,
                        axes=new Vector4(Mathf.Cos(angle),Mathf.Sin(angle),flip,e.fire ? 1 : 0)
                    };
                }
                if (first==count) continue;
                var texture=e.material.mainTexture;
                if (texture==null) return false;
                IntPtr pointer=(e.fire ? flameTexture : smokeTexture).Get(texture);
                IntPtr previous=e.fire ? fire : smoke;
                if (pointer==IntPtr.Zero || (previous!=IntPtr.Zero && previous!=pointer)) return false;
                if (e.fire) fire=pointer;
                else smoke=pointer;
                suppressedStock.Add(mesh);
            }
            if (count==0) return false;
            Array.Sort(sortKeys,instances,0,count);
            if (Native.SubmitStockParticles(sequence,instances,count,smoke,fire)==0) {
                ReportExhaust("stock binding failed");
                return false;
            }
            particleCamera=cam;
            foreach (var mesh in suppressedStock) mesh.forceRenderingOff=true;
            ReportExhaust("stock depth-aware");
            return true;
        }

        void RestoreStock(Camera cam)
        {
            if (ReferenceEquals(particleCamera,null) || particleCamera!=cam) return;
            foreach (var mesh in suppressedStock) if (mesh!=null) mesh.forceRenderingOff=false;
            suppressedStock.Clear();
            particleCamera=null;
        }

        void CaptureExhaust(Camera cam)
        {
            if (Diagnostics!=0) return;
            if (cam.allowMSAA && QualitySettings.antiAliasing>1 &&
                cam.actualRenderingPath!=RenderingPath.DeferredShading)
            {
                ReportExhaust("skipped for multisampled depth");
                return;
            }
            Vessel vessel=FlightGlobals.ActiveVessel;
            RefreshPlumes(vessel);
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
            if (rss ? (body.Radius<=6300000 || body.Radius>=6450000 ||
                       (body.bodyName!="Earth" && body.bodyName!="Kerbin")) : body.bodyName!="Kerbin") return;
            Quaternion basis = Quaternion.Inverse(body.bodyTransform.rotation);
            float tan = Mathf.Tan(cam.fieldOfView * Mathf.Deg2Rad * .5f);
            Put(0, basis * (Vector3)offset, (float)body.Radius);
            float near = cam.nearClipPlane, far = cam.farClipPlane;
            if (!scaled)
            {
                // Reconstruct the clip pair encoded in the actual reversed-Z
                // projection. Rounding m22 at a high far/near ratio can move
                // terrain kilometres in front of an orbital cloud deck.
                // On RSS this clips low clouds until local terrain switches
                // off and the shader falls back to the planet sphere.
                Matrix4x4 gpu = GL.GetGPUProjectionMatrix(cam.projectionMatrix, false);
                if (gpu.m22 >= 0 && gpu.m23 > 0 && gpu.m32 == -1 && gpu.m33 == 0)
                {
                    near = gpu.m23 / (1 + gpu.m22);
                    far = gpu.m22 > 0 ? gpu.m23 / gpu.m22 : float.MaxValue;
                }
            }
            Put(4, (basis * t.right) * (tan * cam.aspect), near * units);
            bool stockFlight = !rss && !scaled && scene == GameScenes.FLIGHT;
            bool msaa = cam.allowMSAA && QualitySettings.antiAliasing > 1;
            if (stockFlight && stockCamera != cam)
            {
                stockCamera = cam;
                stockInverted = msaa;
            }
            if (scaled) FindMapFlare(cam);
            float flip = profile.flip;
            if (flip == 0)
            {
                // Forward MSAA starts on an inverted target. Flight can keep
                // that target even after switching back to one sample.
                bool stockInvertedNow = !rss && (stockFlight ? stockInverted || (!moddedSky && msaa) : msaa);
                bool inverted = cam.actualRenderingPath == RenderingPath.DeferredShading ||
                    (cam.actualRenderingPath == RenderingPath.Forward &&
                     (stockInvertedNow || (scaled && mapHook!=null)));
                flip = inverted ? -1 : 1;
            }
            lastFlip = flip;
            Put(8, (basis * t.up) * (tan * flip), far * units);
            Put(12, basis * t.forward, scaled ? 1 : 0);
            Put(16, basis * (Vector3)(star.position-body.position).normalized, profile.shadows);
            bool hold = scene == GameScenes.FLIGHT && FlightDriver.Pause;
            SetWeather(scaled,hold);
            if (!uiHidden) {
                if (debugView==1) frame[27]=6;
                else if (debugView>=2 && !scaled && scene==GameScenes.FLIGHT)
                    frame[27]=6+debugView;
            }
            CameraEvent drawStage = Stages[profile.stage];
            // Keep the legacy order for unsupported effects and as a fallback.
            bool forwardEffects = scene==GameScenes.FLIGHT && !scaled && profile.stage==0 &&
                frame[27]==0 && cam.actualRenderingPath==RenderingPath.Forward;
            bool stockEffects = forwardEffects && !rss && !moddedSky;
            if (stockEffects)
            {
                Vessel vessel=FlightGlobals.ActiveVessel;
                if (vessel!=null && (vessel.transform.position-t.position).sqrMagnitude<=LocalEffectRangeSq)
                    drawStage = CameraEvent.BeforeForwardAlpha;
            }
            bool newView = first || sequence == 0 || scaled != lastScaled;
            lastScaled = scaled;
            // A gap in event IDs discards history after a scene change, a
            // disabled effect, or a camera that did not render last frame.
            int gap = Time.frameCount - lastFrame;
            if (first || (gap != 1 && !(hold && gap == OnDemandRendering.renderFrameInterval))) ++sequence;
            if (show) { cameraAltitude=offset.magnitude-body.Radius; cameraFov=cam.fieldOfView; }
            lastFrame = Time.frameCount;
            ++sequence;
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
            SubmitWeather(time,body.GetInstanceID(),TimeWarp.fetch == null ? 0f : TimeWarp.CurrentRate);
            // Earth keeps its after-alpha sky and flare ordering. Only stock billboards
            // accepted by SubmitStock are suppressed and excluded from CaptureExhaust.
            if (forwardEffects && UseStockDepth &&
                Native.SubmitStockParticles!=null && offset.magnitude-body.Radius<40000*profile.scale &&
                SubmitStock(cam,flip,tan)) {
                if (stockEffects) drawStage=CameraEvent.BeforeForwardAlpha;
            }
            if (newView || drawStage!=stage) Debug.Log(Prefix + "Selected " + cam.name + " altitude " + (offset.magnitude-body.Radius)
                + " units " + units + " stage " + drawStage + " sun elevation sine " + Vector3.Dot(((Vector3)offset).normalized,
                    (Vector3)(star.position-body.position).normalized));
            bool overlays=scaled && profile.stage==0;
            Attach(cam,scene==GameScenes.FLIGHT && !scaled && !stockEffects,drawStage,overlays);
            if (overlays && offset.magnitude-body.Radius>auroraAltitude && body.scaledBody!=null)
                QueueAurora(cam,body.scaledBody.transform);
        }

        void SetWeather(bool scaled,bool hold)
        {
            // Native replay supplies the integration bounds and SubmitWeather sets
            // the closure and horizon slots before the frame is submitted.
            frame[23]=profile.extinction;
            frame[24]=profile.scale;
            frame[27]=Diagnostics;
            frame[29]=QualitySettings.activeColorSpace==ColorSpace.Linear ? 1 : 0;
            frame[30]=profile.haze;
            frame[32]=profile.shafts;
            frame[33]=profile.shine;
            profile.SetQuality(frame,scaled,hold,screenshot);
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
        MonoBehaviour trajectoryHook;
        System.Reflection.FieldInfo trajectoryMaterialField;
        Material queuedTrails;
        bool trailsLogged;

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
                FindMapTrails(cam);
            }
        }

        // Principia submits transient line meshes during pre-cull. There is
        // no scene Renderer to defer. Only touch its own additive material.
        void FindMapTrails(Camera cam)
        {
            trajectoryHook=null;
            trajectoryMaterialField=null;
            foreach (MonoBehaviour hook in cam.GetComponents<MonoBehaviour>())
            {
                if (hook==null || hook.GetType().FullName!="principia.ksp_plugin_adapter.RenderingActions") continue;
                Type lines=hook.GetType().Assembly.GetType("principia.ksp_plugin_adapter.GLLines");
                if (lines==null) continue;
                var field=lines.GetField("line_material_",
                    System.Reflection.BindingFlags.Static | System.Reflection.BindingFlags.NonPublic);
                if (field==null || field.FieldType!=typeof(Material)) continue;
                trajectoryHook=hook;
                trajectoryMaterialField=field;
                break;
            }
        }

        void QueueMapTrails(Camera cam)
        {
            if (trajectoryHook==null || !trajectoryHook.isActiveAndEnabled) return;
            Material lines=trajectoryMaterialField.GetValue(null) as Material;
            if (lines==null || lines.shader==null || lines.shader.name!="KSP/Particles/Additive" ||
                lines.renderQueue!=3000 || lines.shader.renderQueue!=3000) return;
            // Share Scatterer's sky queue so transparent sorting puts distant
            // trails behind the sky and nearby meshes in front of it.
            suppressedCamera=cam;
            queuedTrails=lines;
            lines.renderQueue=2998;
            if (!trailsLogged)
            {
                Debug.Log(Prefix+"Principia trails sorted with Scatterer sky");
                trailsLogged=true;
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
            // Camera hooks that apply sub-pixel projection jitter run after
            // onPreCull, so read the final projection matrix here before draw.
            if (cam == attached && !lastScaled && Native.SubmitJitter != null)
            {
                Matrix4x4 proj = cam.projectionMatrix;
                float jx = proj.m02;
                float jy = lastFlip * proj.m12;
                if (float.IsNaN(jx) || float.IsInfinity(jx) || Mathf.Abs(jx) > .05f) jx = 0f;
                if (float.IsNaN(jy) || float.IsInfinity(jy) || Mathf.Abs(jy) > .05f) jy = 0f;
                Native.SubmitJitter(sequence, jx, jy);
                if (!jitterLogged && (jx != 0f || jy != 0f))
                {
                    Debug.Log(Prefix + "Camera projection jitter detected (" + jx.ToString("F5") + ", " + jy.ToString("F5") + ")");
                    jitterLogged = true;
                }
            }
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

        void FinishCamera(Camera cam)
        {
            // At pre-cull Unity still exposes the preceding camera's projection.
            // Read Camera 00's own sign here for its next single-sample frame.
            if (cam==stockCamera && cam==attached && !moddedSky && HighLogic.LoadedScene==GameScenes.FLIGHT &&
                cam.actualRenderingPath==RenderingPath.Forward)
            {
                float sign=Shader.GetGlobalVector("_ProjectionParams").x;
                if (sign==-1 || sign==1) stockInverted=sign<0;
            }
            RestoreStock(cam);
            RestoreMapOverlays(cam);
        }

        void RestoreMapOverlays(Camera cam)
        {
            if (ReferenceEquals(suppressedCamera,null) || suppressedCamera!=cam) return;
            if (queuedTrails!=null && queuedTrails.renderQueue==2998) queuedTrails.renderQueue=-1;
            queuedTrails=null;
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

        void Attach(Camera cam,bool replayEffects,CameraEvent drawStage,bool mapFlare=false)
        {
            if (attached != null) Detach(attached);
            buffer.Clear();
            bool afterAlpha = replayEffects && drawStage!=CameraEvent.AfterSkybox && drawStage!=CameraEvent.BeforeForwardAlpha;
            if (afterAlpha && Diagnostics==0) PrepareFlare(cam);
            else ReleaseFlare();
            if (afterAlpha) CaptureExhaust(cam);
            buffer.SetRenderTarget(BuiltinRenderTextureType.CameraTarget);
            buffer.IssuePluginEvent(render, sequence);
            if (mapFlare && mapHook!=null && mapHook.isActiveAndEnabled)
            {
                QueueMapTrails(cam);
                queuedFlare=SuppressMapMesh(cam,mapRenderer,mapFilter);
            }
            stage = drawStage;
            cam.AddCommandBuffer(stage, buffer);
            attached = cam;
        }

        void Detach(Camera cam)
        {
            if (attached != cam) return;
            RestoreStock(cam);
            RestoreMapOverlays(cam);
            if (cam != null) cam.RemoveCommandBuffer(stage, buffer);
            if (flareAttached && cam!=null) cam.RemoveCommandBuffer(CameraEvent.BeforeForwardAlpha,flarePass);
            flareAttached=false;
            attached = null;
        }

        void OnDestroy()
        {
            if (panelRaycaster!=null) Destroy(panelRaycaster);
            GameEvents.onHideUI.Remove(HideUI);
            GameEvents.onShowUI.Remove(ShowUI);
            GameEvents.OnMapExited.Remove(ReleaseMapLock);
            GameEvents.onGameSceneLoadRequested.Remove(SceneChanging);
            ReleaseMapLock();
            if (button!=null && ApplicationLauncher.Instance!=null)
                ApplicationLauncher.Instance.RemoveModApplication(button);
            if (icon!=null) Destroy(icon);
            if (probeScale!=null) Destroy(probeScale);
            Camera.onPreCull -= Prepare;
            Camera.onPreRender -= DrawMapOverlays;
            Camera.onPostRender -= FinishCamera;
            if (attached != null) Detach(attached);
            if (buffer != null) buffer.Release();
            if (flarePass!=null) flarePass.Release();
            if (mapPass!=null) mapPass.Release();
            ReleaseFlare();
            ReleaseExhaust();
        }
    }
}
