using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Text.RegularExpressions;

namespace asvc
{
    // The template defines the keys, their sections and their fallback values.
    // Track line numbers so applying edits preserves comments and other sections.
    internal sealed class SettingsFile
    {
        internal static readonly string[] Presets = { "ULTRA","HIGH","BALANCED","FAST","CUSTOM","NONE" };
        internal const string Selection = "QUALITY/preset";
        internal const string Archive = "WEATHER/weatherFile";
        internal readonly Dictionary<string,string> Values = new Dictionary<string,string>();
        internal readonly List<string> Keys = new List<string>();
        readonly Dictionary<string,int> positions = new Dictionary<string,int>();
        readonly Dictionary<string,int> ends = new Dictionary<string,int>();
        readonly List<string> lines;
        readonly string newline;
        static readonly Regex Assignment = new Regex(@"^(\s*(\w+)\s*=\s*)([^/,\s]+(?:\s*,\s*[^/,\s]+)*)(\s*(?://.*)?)$");

        internal static string Preset(string name)
        {
            foreach (string preset in Presets)
                if (String.Equals(name,preset,StringComparison.OrdinalIgnoreCase)) return preset;
            throw new FormatException("Unknown quality preset " + name);
        }

        internal SettingsFile(string text)
        {
            newline=text.Contains("\r\n") ? "\r\n" : "\n";
            lines=new List<string>(text.Replace("\r\n","\n").Split('\n'));
            string section=null, pending=null;
            for (int i=0;i<lines.Count;i++) {
                string token=lines[i].Split(new[]{"//"},2,StringSplitOptions.None)[0].Trim();
                if (token=="") continue;
                if (pending!=null && token=="{") {
                    if (section==null && pending!="ASVC") throw new FormatException("Expected ASVC");
                    section=section==null ? "" : section+pending+"/";
                    pending=null;
                    continue;
                }
                if (pending==null && section!=null && token=="}") {
                    if (ends.ContainsKey(section)) throw new FormatException("Duplicate section "+section);
                    ends.Add(section,i);
                    section=section=="" ? null : Parent(section);
                    continue;
                }
                if (pending==null && Regex.IsMatch(token,@"^\w+$")) { pending=token; continue; }
                Match m=Assignment.Match(lines[i]);
                if (pending!=null || section==null || !m.Success)
                    throw new FormatException("Invalid settings line "+(i+1));
                string key=section+m.Groups[2].Value;
                if (Values.ContainsKey(key)) throw new FormatException("Duplicate "+key);
                Keys.Add(key);
                Values.Add(key,m.Groups[3].Value);
                positions.Add(key,i);
            }
            if (section!=null || pending!=null || !ends.ContainsKey(""))
                throw new FormatException("Incomplete ASVC settings");
        }

        static string Parent(string section)
        {
            return section.Substring(0,section.LastIndexOf('/',section.Length-2)+1);
        }

        internal string Edit(Dictionary<string,string> changes)
        {
            var result=new List<string>(lines);
            var missing=new Dictionary<string,string>();
            foreach (var edit in changes) {
                string value=edit.Value.Trim();
                bool list=edit.Key.EndsWith("/warpDivisors",StringComparison.Ordinal);
                if (!Regex.IsMatch(value,list ? @"^[0-9, \t]+$" : @"^[a-zA-Z0-9_.+\-]+$"))
                    throw new FormatException("Invalid "+edit.Key);
                int i;
                if (positions.TryGetValue(edit.Key,out i)) {
                    Match m=Assignment.Match(lines[i]);
                    result[i]=m.Groups[1].Value+value+m.Groups[4].Value;
                } else missing.Add(edit.Key,value);
            }
            // An older user file may lack an entire section added in an update.
            if (missing.Count!=0) {
                string text=String.Join(newline,result.ToArray());
                foreach (var item in missing) text=new SettingsFile(text).Insert(item.Key,item.Value);
                return text;
            }
            return String.Join(newline,result.ToArray());
        }

        string Insert(string key,string value)
        {
            string section=key.Substring(0,key.LastIndexOf('/')+1);
            string indent=new string(' ',4*section.Split('/').Length);
            string block=indent+key.Substring(section.Length)+" = "+value;
            while (!ends.ContainsKey(section)) {
                string parent=Parent(section);
                indent=indent.Substring(4);
                block=indent+section.Substring(parent.Length).TrimEnd('/')+newline+
                      indent+"{"+newline+block+newline+indent+"}";
                section=parent;
            }
            lines.Insert(ends[section],block);
            return String.Join(newline,lines.ToArray());
        }

        internal Dictionary<string,string> WithDefaults(SettingsFile defaults)
        {
            var data=new Dictionary<string,string>(defaults.Values);
            // Preserve the old shared list under BALANCED until the user
            // saves a preset-specific value. Explicit edits take precedence.
            string legacy;
            if (Values.TryGetValue("ORBIT_DETAIL/warpDivisors",out legacy))
                data["QUALITY/BALANCED/warpDivisors"]=legacy;
            foreach (var kv in Values) data[kv.Key]=kv.Value;
            data[Selection]=Preset(data[Selection]);
            return data;
        }

        static string OldName(string key)
        {
            switch (key) {
                case "flightDivisor": return "divisor";
                case "weatherSpeed": return "replaySpeed";
                case "weatherOffsetLongitude": return "weatherLongitude";
                case "cloudLowAltitude": return "replayLow";
                case "cloudMidAltitude": return "replayMid";
                case "cloudHighAltitude": return "replayHigh";
                case "cloudScale": return "scale";
            }
            foreach (string prefix in new[]{"cloud","lighting","relief","shadow","lowShadow"})
                if (key.StartsWith(prefix,StringComparison.Ordinal) && (key.EndsWith("Start") || key.EndsWith("End")))
                    return (prefix=="cloud" ? "orbitMip" : prefix=="lighting" ? "orbitLightMip" :
                            "orbit"+Char.ToUpperInvariant(prefix[0])+prefix.Substring(1))+key.Substring(prefix.Length);
            return key;
        }

        internal static SettingsFile Open(string path,SettingsFile defaults,bool earth)
        {
            if (File.Exists(path)) return new SettingsFile(File.ReadAllText(path));
            var edits=new Dictionary<string,string>();
            foreach (bool rss in new[]{false,true}) {
                string legacy=Path.Combine(Path.GetDirectoryName(path),rss ? "rss" : "home");
                if (!File.Exists(legacy+".cfg")) continue;
                var old=new SettingsFile(File.ReadAllText(legacy+".cfg"));
                // Do not pin an older release's untouched planetary calibration.
                string reference=legacy+"_default.cfg";
                if (File.Exists(reference)) {
                    var baseline=new SettingsFile(File.ReadAllText(reference));
                    foreach (var entry in baseline.Values) {
                        string actual;
                        if (old.Values.TryGetValue(entry.Key,out actual) && actual==entry.Value)
                            old.Values.Remove(entry.Key);
                    }
                }
                foreach (string key in defaults.Keys) {
                    string group=key.Substring(0,key.LastIndexOf('/')+1);
                    if (group=="EARTH/" || group=="KERBIN/") {
                        if (group!=(rss ? "EARTH/" : "KERBIN/")) continue;
                    } else if (rss!=earth || (group.StartsWith("QUALITY/") && group!="QUALITY/BALANCED/")) continue;
                    string value;
                    if (old.Values.TryGetValue(OldName(key.Substring(group.Length)),out value))
                        edits[key]=value;
                }
            }
            string text=defaults.Edit(edits);
            var file=new SettingsFile(text);
            new Profile(file.Values,earth);
            Write(path,text,false);
            return file;
        }

        internal Profile Apply(string path,Dictionary<string,string> original,Dictionary<string,string> values,
                               bool earth,out Dictionary<string,string> data)
        {
            var disk=new SettingsFile(File.ReadAllText(path));
            var changes=new Dictionary<string,string>();
            foreach (string key in Keys)
                if (values[key]!=original[key]) changes[key]=values[key];
            string text=disk.Edit(changes);
            var edited=new SettingsFile(text);
            data=edited.WithDefaults(this);
            // A user may have edited several presets before pressing Apply.
            foreach (string name in SettingsFile.Presets) {
                if (name=="NONE") continue;
                var candidate=new Dictionary<string,string>(data);
                candidate[SettingsFile.Selection]=name;
                new Profile(candidate,earth);
            }
            Profile next=new Profile(data,earth);
            if (changes.Count!=0) {
                changes[SettingsFile.Selection]=next.preset;
                SettingsFile.Write(path,disk.Edit(changes),true);
            }
            return next;
        }

        internal static void Write(string path,string text,bool replace)
        {
            string temp=path+"."+Guid.NewGuid().ToString("N")+".tmp";
            try {
                File.WriteAllText(temp,text);
                if (replace) File.Replace(temp,path,null);
                else File.Move(temp,path);
            } finally { if (File.Exists(temp)) File.Delete(temp); }
        }
    }

    internal sealed class Profile
    {
        internal readonly string preset, weatherFile, replayDefines;
        internal readonly float divisor, mapDivisor, steps, cameraTermination, extinction, shadows, scale, flip, diagnostics;
        internal readonly float haze, shafts, shine, replayLow, replayMid, replayHigh, weatherLongitude, replaySpeed;
        internal readonly float horizonFade, lowAltitudeOpticalDepth, overcastClosure;
        internal readonly bool reducePausedRendering, menuClouds, horizonScattering, depthAwareExhaust;
        internal readonly int stage, sunlightProbes;

        // Pair order matches the shader's four orbital filter registers.
        static readonly string[] OrbitPairs = { "cloud30","cloud30Far","cloud84","lighting30",
                                               "lighting84","relief","shadow","lowShadow" };
        // The 16 orbital edges are followed by cumulus frequency and width, then global width and frequency scales.
        internal readonly float[] orbitDetail=new float[OrbitPairs.Length*2+4];
        readonly int[] warpDivisors=new int[6];

        internal int WarpDivisor(float rate)
        {
            int threshold=1000000;
            for (int i=warpDivisors.Length-1;i>=0;i--,threshold/=10)
                if (rate>=threshold) return warpDivisors[i];
            return 1;
        }

        void ReadWarpDivisors(Dictionary<string,string> data,string key)
        {
            string[] divisors=data[key].Split(',');
            if (divisors.Length!=warpDivisors.Length)
                throw new FormatException(key+" needs six values from 10x to 1000000x");
            for (int i=0;i<divisors.Length;i++) {
                int value;
                if (!int.TryParse(divisors[i].Trim(),NumberStyles.None,CultureInfo.InvariantCulture,out value) ||
                    value<1 || value>32 || (value & (value-1))!=0)
                    throw new FormatException("Use 1, 2, 4, 8, 16 or 32 in "+key);
                warpDivisors[i]=value;
            }
        }

        internal static string EarthSource(string path,string defines,bool earthProfile)
        {
            // Both planets use the Earth replay pipeline. Compile out Kerbin
            // lighting on Earth to keep the RSS and Sol shader bytecode stable.
            string planet=earthProfile ? "#define ASVC_EARTH_PROFILE 1\n" : "#define ASVC_KERBIN_PROFILE 1\n";
            return "#define ASVC_EARTH 1\n"+planet+defines+File.ReadAllText(path);
        }

        internal Profile(Dictionary<string,string> data,bool earth)
        {
            preset=SettingsFile.Preset(data[SettingsFile.Selection]);
            weatherFile=data[SettingsFile.Archive];
            if (!Regex.IsMatch(weatherFile,@"^[\w-][\w.-]*\.asvr$",RegexOptions.IgnoreCase))
                throw new FormatException("Expected an .asvr filename in PluginData/Weather");
            string planet=earth ? "EARTH/" : "KERBIN/";
            if (preset!="NONE") {
                string quality="QUALITY/"+preset+"/";
                divisor=Int(data,quality+"flightDivisor",1,4);
                mapDivisor=Int(data,quality+"mapDivisor",1,4);
                steps=Int(data,quality+"steps",16,192);
                sunlightProbes=Int(data,quality+"sunlightProbes",1,preset=="ULTRA" ? 32 : 15);
                cameraTermination=Read(data,quality+"cameraTermination",.001f,.1f);
                ReadWarpDivisors(data,quality+"warpDivisors");
            }
            extinction=Read(data,planet+"extinction",0,.02f);
            scale=Read(data,planet+"cloudScale",.1f,10);
            shafts=Read(data,planet+"sunShafts",0,1);
            haze=Read(data,planet+"haze",0,1);
            horizonScattering=earth && Int(data,planet+"horizonScattering",0,1)==1;
            lowAltitudeOpticalDepth=earth ? Read(data,planet+"lowAltitudeOpticalDepth",0,1) : .5f;
            replayLow=Read(data,planet+"cloudLowAltitude",100,49998);
            replayMid=Read(data,planet+"cloudMidAltitude",101,49999);
            replayHigh=Read(data,planet+"cloudHighAltitude",102,50000);
            if (!(replayLow<replayMid && replayMid<replayHigh))
                throw new FormatException("Expected cloudLowAltitude < cloudMidAltitude < cloudHighAltitude");
            depthAwareExhaust=!earth && Int(data,"KERBIN/depthAwareExhaust",0,1)==1;
            weatherLongitude=Read(data,planet+"weatherOffsetLongitude",-180,180);
            replaySpeed=Read(data,"WEATHER/weatherSpeed",0,100);
            overcastClosure=Read(data,"APPEARANCE/overcastClosure",0,1);
            horizonFade=Read(data,"APPEARANCE/horizonFade",0,1);
            shadows=Read(data,"APPEARANCE/shadows",0,1);
            shine=Read(data,"APPEARANCE/planetShine",0,1);
            menuClouds=Int(data,"GENERAL/menuClouds",0,1)==1;
            reducePausedRendering=Int(data,"GENERAL/reducePausedRendering",0,1)==1;
            flip=Int(data,"DEBUG/flipY",-1,1);
            diagnostics=Int(data,"DEBUG/diagnostics",0,5);
            stage=Int(data,"DEBUG/stage",0,4);
            for (int i=0;i<OrbitPairs.Length;i++) {
                string prefix="ORBIT_DETAIL/"+OrbitPairs[i];
                orbitDetail[i*2]=Read(data,prefix+"Start",0,100000);
                orbitDetail[i*2+1]=Read(data,prefix+"End",0,100000);
                if (orbitDetail[i*2+1]<=orbitDetail[i*2])
                    throw new FormatException(OrbitPairs[i]+"End must exceed Start");
            }
            orbitDetail[16]=Read(data,"CLOUDS/noiseFrequency",.001f,.5f);
            orbitDetail[17]=Read(data,"CLOUDS/edgeWidth",.001f,.3f);
            orbitDetail[18]=Read(data,"CLOUDS/edgeWidthScale",0,10);
            orbitDetail[19]=Read(data,"CLOUDS/frequencyScale",0,10);
            int sparse=Int(data,"EXPERIMENTAL/sparseCumulus",0,1);
            int sun=Int(data,"EXPERIMENTAL/distantSunProbes",0,15);
            int cutoff=Int(data,"EXPERIMENTAL/weakLayerCut",0,3);
            int distant=Int(data,"EXPERIMENTAL/distantSampling",0,2);
            int coarse=Int(data,"EXPERIMENTAL/coarseWeather",0,1);
            replayDefines = (sparse==0 ? "" : "#define ASVC_SPARSE_CUMULUS 1\n")
                + (sun==0 ? "" : "#define ASVC_DISTANT_SUN "+sun.ToString(CultureInfo.InvariantCulture)+"\n")
                + (cutoff==0 ? "" : cutoff==3 ? "#define ASVC_SOFT_MIX 1\n"
                   : "#define ASVC_BLEND_CUT "+(cutoff==1 ? ".035" : ".05")+"\n")
                + (distant==0 ? "" : "#define ASVC_DISTANT_STEP "+(distant==1 ? "390" : "580")+"\n")
                + (coarse==0 ? "" : "#define ASVC_COARSE_WEATHER 1\n");
        }

        internal void SetQuality(float[] frame,bool scaled,bool hold,bool screenshot)
        {
            // F1 always uses the original photo budget, independent of user presets.
            frame[25]=screenshot ? 160 : steps;
            frame[28]=screenshot ? 1 : scaled ? mapDivisor : hold ? -divisor : divisor;
            frame[34]=screenshot ? 32 : sunlightProbes;
            frame[35]=screenshot ? .012f : cameraTermination;
        }

        static int Int(Dictionary<string,string> data,string key,int min,int max)
        {
            float value=Read(data,key,min,max);
            if (value!=(int)value) throw new FormatException("Expected an integer for "+key);
            return (int)value;
        }

        static float Read(Dictionary<string,string> data,string key,float min,float max)
        {
            float value;
            if (!float.TryParse(data[key],NumberStyles.Float,CultureInfo.InvariantCulture,out value) ||
                !(value>=min && value<=max)) throw new FormatException("Invalid "+key);
            return value;
        }
    }
}
