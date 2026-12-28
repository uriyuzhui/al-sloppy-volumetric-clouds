// Run beside the staged native module so it uses the same cache path as KSP.
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using asvc;

static class ReleaseShaders
{
    delegate void Progress(int index, int total);

    [DllImport("asvc64.d3d11", ExactSpelling=true)]
    static extern int PrepareReplayShaders([MarshalAs(UnmanagedType.LPUTF8Str)] string source, Progress progress);

    [DllImport("asvc64.d3d11", ExactSpelling=true)]
    static extern void Status(StringBuilder message, int length);

    [DllImport("asvc64.d3d11", ExactSpelling=true)]
    static extern void SetShaderCache([MarshalAs(UnmanagedType.LPUTF8Str)] string directory);

    static int Main(string[] args)
    {
        bool earth = args[0] == "Earth";
        bool verify = args[1] == "verify";
        if (!verify) SetShaderCache(Path.GetFullPath("shader_cache"));
        var defaults = new SettingsFile(File.ReadAllText("settings.cfg.default"));
        var profile = new Profile(defaults.Values, earth);
        string source = Profile.EarthSource("asvc.hlsl", profile.replayDefines, earth);
        int compiled = 0;
        var timer = System.Diagnostics.Stopwatch.StartNew();
        if (PrepareReplayShaders(source, delegate(int index, int total) {
            if (verify) {
                Console.Error.WriteLine("{0} release shader cache miss at pass {1}/{2}", args[0], index, total);
                Environment.Exit(1);
            }
            ++compiled;
        }) == 0) {
            var error = new StringBuilder(4096);
            Status(error, error.Capacity);
            Console.Error.WriteLine(error);
            return 1;
        }
        Console.WriteLine("{0} {1}: compiled {2} in {3:F3}s", args[0], args[1], compiled, timer.Elapsed.TotalSeconds);
        return 0;
    }
}
