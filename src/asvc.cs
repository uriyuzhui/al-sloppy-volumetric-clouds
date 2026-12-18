using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using UnityEngine;
using UnityEngine.Rendering;

[assembly: System.Reflection.AssemblyTitle("Al Sloppy Volumetric Clouds")]
[assembly: System.Reflection.AssemblyVersion("0.1.0.0")]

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
        internal delegate int ReloadProc(string shader);
        internal delegate void SubmitProc(int id, float[] values);
        internal delegate void StatusProc(StringBuilder result, int length);
        internal static SetupProc Setup;
        internal static ReloadProc Reload;
        internal static SubmitProc Submit;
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
            Submit = Bind<SubmitProc>(dll,"SubmitFrame");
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
        public readonly int stage;
        public readonly float haze, mapDivisor, stormTop, shafts, shine;

        public Profile(string path)
        {
            ConfigNode data = ConfigNode.Load(path).GetNode("ASVC");
            bottom = Read(data,"base",100,30000);
            top = Read(data,"top",bottom+200,50000);
            stormTop = data.HasValue("stormTop") ? Read(data,"stormTop",top,50000) : top;
            wind = Read(data,"wind",-200,200);
            cover = Read(data,"coverage",0,1);
            extinction = Read(data,"extinction",0,.02f);
            shadows = Read(data,"shadows",0,1);
            scale = Read(data,"scale",.1f,10);
            divisor = Mathf.Round(Read(data,"divisor",1,4));
            steps = Mathf.Round(Read(data,"steps",16,192));
            flip = Mathf.Round(Read(data,"flipY",-1,1));
            haze = Read(data,"haze",0,1);
            shafts = data.HasValue("sunShafts") ? Read(data,"sunShafts",0,1) : .8f;
            shine = data.HasValue("planetShine") ? Read(data,"planetShine",0,1) : .65f;
            mapDivisor = Mathf.Round(Read(data,"mapDivisor",1,4));
            diagnostics = Read(data,"diagnostics",0,5);
            stage = (int)Read(data,"stage",0,3);
        }

        static float Read(ConfigNode data, string key, float min, float max)
        {
            float value;
            if (!float.TryParse(data.GetValue(key), NumberStyles.Float, CultureInfo.InvariantCulture, out value)
                || !(value >= min && value <= max)) throw new FormatException("Invalid " + key);
            return value;
        }
    }

    [KSPAddon(KSPAddon.Startup.MainMenu, true)]
    public sealed class Sky : MonoBehaviour
    {
        const string Prefix = "[asvc] ";
        static readonly CameraEvent[] Stages = { CameraEvent.AfterForwardAlpha,
            CameraEvent.BeforeImageEffects, CameraEvent.AfterEverything, CameraEvent.AfterSkybox };
        CameraEvent stage;
        readonly float[] frame = new float[36];
        readonly HashSet<int> seen = new HashSet<int>();
        string directory, shaderPath, configPath, status;
        DateTime shaderTime, configTime;
        Profile profile;
        IntPtr render;
        CommandBuffer buffer;
        Camera attached;
        int sequence, lastFrame;
        bool active = true;
        bool lastScaled;
        float nextPoll;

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
                shaderTime = File.GetLastWriteTimeUtc(shaderPath);
                configTime = File.GetLastWriteTimeUtc(configPath);
                profile = new Profile(configPath);
                Native.Load(Path.Combine(directory,"asvc64.d3d11"));
                byte[] bytes = File.ReadAllBytes(Path.Combine(directory,"billow.raw"));
                if (bytes.Length != 128*128*128*4) throw new InvalidDataException("Invalid noise size");
                render = Native.Setup(Texture2D.whiteTexture.GetNativeTexturePtr(), bytes, File.ReadAllText(shaderPath));
                if (render == IntPtr.Zero) throw new InvalidOperationException(Native.Report());
                buffer = new CommandBuffer { name = "asvc / home world" };
                Camera.onPreCull += Prepare;
                Debug.Log(Prefix + "Ready. Alt+C toggles clouds. Color space " + QualitySettings.activeColorSpace);
            }
            catch (Exception ex) { Debug.LogError(Prefix + ex); enabled = false; }
        }

        void Update()
        {
            if ((Input.GetKey(KeyCode.LeftAlt) || Input.GetKey(KeyCode.RightAlt)) && Input.GetKeyDown(KeyCode.C))
            {
                active = !active;
                Debug.Log(Prefix + "Active " + active);
            }
            if (Time.realtimeSinceStartup < nextPoll) return;
            nextPoll = Time.realtimeSinceStartup + 1;
            try
            {
                DateTime time = File.GetLastWriteTimeUtc(configPath);
                if (time != configTime)
                {
                    configTime = time;
                    profile = new Profile(configPath);
                    Debug.Log(Prefix + "Updated home profile");
                }
                time = File.GetLastWriteTimeUtc(shaderPath);
                if (time != shaderTime)
                {
                    shaderTime = time;
                    if (Native.Reload(File.ReadAllText(shaderPath)) == 0) Debug.LogError(Prefix + Native.Report());
                    else Debug.Log(Prefix + "Updated shaders");
                }
                string current = Native.Report();
                if (status != current) { status = current; Debug.Log(Prefix + current); }
            }
            catch (Exception ex) { Debug.LogError(Prefix + ex); }
        }

        void Put(int i, Vector3 xyz, float w)
        {
            frame[i] = xyz.x; frame[i+1] = xyz.y; frame[i+2] = xyz.z; frame[i+3] = w;
        }

        void Prepare(Camera cam)
        {
            // Keep the buffer through all post-render events, including image effects.
            if (cam == attached) Detach(cam);
            GameScenes scene = HighLogic.LoadedScene;
            if (!active || cam.cameraType != CameraType.Game || cam.orthographic ||
                (scene != GameScenes.FLIGHT && scene != GameScenes.SPACECENTER && scene != GameScenes.TRACKSTATION)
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
            double phase = time * profile.wind / body.Radius;
            Quaternion basis = Quaternion.AngleAxis((float)(-phase * Mathf.Rad2Deg % 360), Vector3.up)
                             * Quaternion.Inverse(body.bodyTransform.rotation);
            float tan = Mathf.Tan(cam.fieldOfView * Mathf.Deg2Rad * .5f);
            Put(0, basis * (Vector3)offset, (float)body.Radius);
            Put(4, (basis * t.right) * (tan * cam.aspect), cam.nearClipPlane * units);
            float flip = profile.flip;
            if (flip == 0) flip = cam.actualRenderingPath == RenderingPath.DeferredShading ? -1 : 1;
            Put(8, (basis * t.up) * (tan * flip), cam.farClipPlane * units);
            Put(12, basis * t.forward, scaled ? 1 : 0);
            Put(16, basis * (Vector3)(star.position-body.position).normalized, profile.shadows);
            frame[20] = profile.bottom; frame[21] = profile.top;
            frame[22] = profile.cover; frame[23] = profile.extinction;
            frame[24] = profile.scale; frame[25] = profile.steps;
            // Periodic evolution follows game time independently of planet radius.
            frame[26] = profile.wind == 0 ? 0 : (float)((time % 21600) * (2 * Math.PI / 21600));
            frame[27] = profile.diagnostics;
            frame[28] = scaled ? profile.mapDivisor : profile.divisor;
            frame[29] = QualitySettings.activeColorSpace == ColorSpace.Linear ? 1 : 0;
            frame[30] = profile.haze;
            frame[31] = profile.stormTop;
            frame[32] = profile.shafts;
            frame[33] = profile.shine;
            if (first || sequence == 0 || scaled != lastScaled) Debug.Log(Prefix + "Selected " + cam.name + " altitude " + (offset.magnitude-body.Radius)
                + " units " + units + " sun elevation sine " + Vector3.Dot(((Vector3)offset).normalized,
                    (Vector3)(star.position-body.position).normalized));
            lastScaled = scaled;
            // A gap in event IDs discards history after a scene change, a
            // disabled effect, or a camera that did not render last frame.
            if (Time.frameCount != lastFrame + 1 || first) ++sequence;
            lastFrame = Time.frameCount;
            Native.Submit(++sequence, frame);
            if (attached != null) Detach(attached);
            buffer.Clear();
            buffer.SetRenderTarget(BuiltinRenderTextureType.CameraTarget);
            buffer.IssuePluginEvent(render, sequence);
            stage = Stages[profile.stage];
            cam.AddCommandBuffer(stage, buffer);
            attached = cam;
        }

        void Detach(Camera cam)
        {
            if (attached != cam) return;
            if (cam != null) cam.RemoveCommandBuffer(stage, buffer);
            attached = null;
        }

        void OnDestroy()
        {
            Camera.onPreCull -= Prepare;
            if (attached != null) Detach(attached);
            if (buffer != null) buffer.Release();
        }
    }
}
