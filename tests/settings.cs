using System;
using System.Collections.Generic;
using System.IO;
using asvc;

static class SettingsTests
{
    static void Check(bool ok,string message)
    {
        if (!ok) throw new Exception(message);
    }

    static void Main()
    {
        string root=Path.Combine(".build","runs","settings-"+Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(root);
        string path=Path.Combine(root,"settings.cfg");
        string template=File.ReadAllText("GameData/AlSloppyVolumetricClouds/PluginData/settings.cfg.default");
        var defaults=new SettingsFile(template);
        var file=SettingsFile.Open(path,defaults,true);
        Check(File.ReadAllText(path)==template,"First launch");
        var data=file.WithDefaults(defaults);
        var kerbin=new Profile(data,false);
        var earth=new Profile(data,true);
        Check(earth.WarpDivisor(100)==1 && earth.WarpDivisor(1000)==1 && kerbin.WarpDivisor(9999)==1 &&
              earth.WarpDivisor(10000)==4 && earth.WarpDivisor(100000)==8 && earth.WarpDivisor(1000000)==16,
              "Default orbit warp tiers");
        Check(kerbin.replayMid==5550 && kerbin.weatherLongitude==174 && earth.replayMid==6500 &&
              earth.weatherLongitude==0 && earth.orbitDetail[15]==1480,"Planet selection");
        Check(new Profile(data,false).depthAwareExhaust && !new Profile(data,true).depthAwareExhaust,
              "Planet exhaust defaults");
        Check(kerbin.orbitDetail[20]==1 && earth.orbitDetail[20]==0,"Planet relief defaults");
        data["EARTH/depthAwareExhaust"]="1";
        data["EARTH/undersideRelief"]="0.65";
        data["KERBIN/undersideRelief"]="0";
        var adjusted=new Profile(data,true);
        Check(adjusted.depthAwareExhaust && adjusted.orbitDetail[20]==.65f &&
              new Profile(data,false).orbitDetail[20]==0 && adjusted.replayDefines==earth.replayDefines,
              "Independent runtime lighting and exhaust controls");
        data["EARTH/depthAwareExhaust"]="0";
        data["EARTH/undersideRelief"]="0";
        data["KERBIN/undersideRelief"]="1";
        var prior=new SettingsFile(template.Replace("depthAwareExhaust = 1","").Replace("depthAwareExhaust = 0","")
            .Replace("undersideRelief = 1","").Replace("undersideRelief = 0",""));
        Check(new Profile(prior.WithDefaults(defaults),false).orbitDetail[20]==1 &&
              new Profile(prior.WithDefaults(defaults),true).orbitDetail[20]==0,"Earlier planet settings");
        Check(new Profile(prior.WithDefaults(defaults),false).depthAwareExhaust,"Earlier Kerbin settings");
        data["KERBIN/depthAwareExhaust"]="0";
        Check(!new Profile(data,false).depthAwareExhaust,"Legacy exhaust toggle");
        data["KERBIN/depthAwareExhaust"]="1";
        var mix=file.WithDefaults(defaults);
        string[] defines={"","#define ASVC_BLEND_CUT .035\n","#define ASVC_BLEND_CUT .05\n",
                          "#define ASVC_SOFT_MIX 1\n"};
        Check(earth.replayDefines=="","Default cloud mix");
        for (int i=0;i<defines.Length;i++) {
            mix["EXPERIMENTAL/weakLayerCut"]=i.ToString();
            Check(new Profile(mix,true).replayDefines==defines[i] &&
                  new Profile(mix,false).replayDefines==defines[i],"Cloud mix "+i);
        }
        mix["EXPERIMENTAL/weakLayerCut"]="4";
        try { new Profile(mix,true); throw new Exception("Invalid cloud mix accepted"); }
        catch (FormatException) {}
        float[] frame=new float[36];
        float[][] expected={
            new float[]{1,1,160,32,.012f},new float[]{1,1,64,12,.02f},
            new float[]{2,1,32,8,.03f},new float[]{3,2,24,3,.04f},new float[]{4,4,16,1,.1f}
        };
        int[][] warp={
            new[]{1,1,1,2,4,8},new[]{1,1,1,4,8,16},new[]{1,1,1,4,8,16},
            new[]{1,2,4,8,16,32},new[]{1,4,8,16,32,32}
        };
        for(int i=0;i<SettingsFile.Presets.Length;i++) {
            string name=SettingsFile.Presets[i];
            data[SettingsFile.Selection]=name.Substring(0,1)+name.Substring(1).ToLowerInvariant();
            var profile=new Profile(data,true);
            Check(profile.preset==name,"Case insensitive "+name);
            if (name=="NONE") continue;
            for (int j=0,rate=10;j<6;j++,rate*=10)
                Check(profile.WarpDivisor(rate)==warp[i][j],name+" warp "+rate);
            var row=expected[i];
            profile.SetQuality(frame,false,true,true);
            Check(frame[28]==1 && frame[25]==160 && frame[34]==32 && frame[35]==.012f,"F1");
            profile.SetQuality(frame,false,false,false);
            Check(frame[28]==row[0] && frame[25]==row[2] && frame[34]==row[3] && frame[35]==row[4],name);
            profile.SetQuality(frame,true,false,false);
            Check(frame[28]==row[1],name+" map");
        }
        Check(File.ReadAllText(path)==template,"Screenshot changed file");
        var applied=file.WithDefaults(defaults);
        foreach (string choice in new[]{"NONE","BALANCED"}) {
            var selection=new Dictionary<string,string>(applied);
            selection[SettingsFile.Selection]=choice;
            var selected=defaults.Apply(path,applied,selection,true,out applied);
            var reopened=SettingsFile.Open(path,defaults,true).WithDefaults(defaults);
            Check(selected.preset==choice && reopened[SettingsFile.Selection]==choice,"Save preset "+choice);
        }
        string partial="ASVC\n{\n    QUALITY\n    {\n        preset = bALanCed // keep\n    }\n}\n";
        File.WriteAllText(path,partial);
        var original=SettingsFile.Open(path,defaults,true).WithDefaults(defaults);
        Check(original[SettingsFile.Selection]=="BALANCED" && File.ReadAllText(path)==partial,"Fallback");
        var edits=new Dictionary<string,string>(original);
        Check(new Profile(original,true).WarpDivisor(1000)==1,"Fallback for pre-warp settings");
        Check(new Profile(original,true).lowAltitudeOpticalDepth==.5f,"Legacy cloud haze default");
        var oldClouds=new Profile(original,false);
        Check(oldClouds.orbitDetail[16]==.093f && oldClouds.orbitDetail[17]==.065f,
              "Legacy cumulus noise defaults");
        Check(oldClouds.orbitDetail[18]==1 && oldClouds.orbitDetail[19]==1,"Legacy global scale defaults");
        edits["CLOUDS/edgeWidthScale"]="0";
        edits["CLOUDS/frequencyScale"]="10";
        edits["CLOUDS/noiseFrequency"]="0.186";
        edits["CLOUDS/edgeWidth"]="0.12";
        const string balanced="QUALITY/BALANCED/warpDivisors";
        var legacy=new SettingsFile("ASVC\n{\n ORBIT_DETAIL\n {\n warpDivisors = 1,1,2,4,8,16\n }\n}\n");
        var inherited=legacy.WithDefaults(defaults);
        Check(new Profile(inherited,true).WarpDivisor(1000)==2,"Old shared warp list");
        inherited[SettingsFile.Selection]="FAST";
        Check(new Profile(inherited,false).WarpDivisor(1000)==4,"Independent FAST default");
        var scoped=new SettingsFile(legacy.Edit(new Dictionary<string,string>{{balanced,"1,1,8,8,16,32"}}));
        Check(new Profile(scoped.WithDefaults(defaults),true).WarpDivisor(1000)==8,"Preset overrides legacy");
        edits[balanced]="2,4, 8 ,16, 1, 2";
        edits["QUALITY/FAST/warpDivisors"]="1,2,8,16,32,32";
        edits["EARTH/cloudScale"]="2";
        edits["EARTH/lowAltitudeOpticalDepth"]="0.75";
        edits["QUALITY/CUSTOM/steps"]="36";
        edits["QUALITY/CUSTOM/flightDivisor"]="3";
        edits["QUALITY/FAST/steps"]="27";
        File.AppendAllText(path,"// external edit\n");
        earth=defaults.Apply(path,original,edits,true,out data);
        Check(earth.lowAltitudeOpticalDepth==.75f && new Profile(data,false).lowAltitudeOpticalDepth==.5f,
              "Earth-only haze strength");
        string saved=File.ReadAllText(path);
        Check(saved.Contains("preset = BALANCED // keep") && saved.Contains("// external edit"),"Comments and casing");
        data=new SettingsFile(saved).WithDefaults(defaults);
        var loadedClouds=new Profile(data,false);
        Check(loadedClouds.orbitDetail[16]==.186f && loadedClouds.orbitDetail[17]==.12f &&
              earth.orbitDetail[16]==.186f && earth.orbitDetail[17]==.12f,"Shared noise edits");
        Check(loadedClouds.orbitDetail[18]==0 && loadedClouds.orbitDetail[19]==10 &&
              earth.orbitDetail[18]==0 && earth.orbitDetail[19]==10,"Shared global scales");
        foreach (string field in new[]{"edgeWidthScale","frequencyScale"})
            foreach (string value in new[]{"-0.01","10.01","NaN"}) {
                var invalid=new Dictionary<string,string>(data);
                invalid["CLOUDS/"+field]=value;
                try { new Profile(invalid,true); throw new Exception("Invalid scale accepted"); }
                catch (FormatException) {}
            }
        foreach (string field in new[]{"noiseFrequency","edgeWidth"}) {
            var invalid=new Dictionary<string,string>(data);
            invalid["CLOUDS/"+field]="0";
            try { new Profile(invalid,true); throw new Exception("Invalid noise value accepted"); }
            catch (FormatException) {}
        }
        Check(earth.WarpDivisor(9.99f)==1 && earth.WarpDivisor(10)==2 && earth.WarpDivisor(99)==2 &&
              earth.WarpDivisor(100)==4 && earth.WarpDivisor(999)==4 && earth.WarpDivisor(1000)==8 &&
              earth.WarpDivisor(10000)==16 && earth.WarpDivisor(100000)==1 && earth.WarpDivisor(10000000)==2,
              "Custom warp tiers");
        string commented=saved.Replace("2,4, 8 ,16, 1, 2","2,4, 8 ,16, 1, 2 // my list");
        File.WriteAllText(path,commented);
        edits=new Dictionary<string,string>(data);
        edits[balanced]="1,1,1,4,8,16";
        defaults.Apply(path,data,edits,true,out data);
        saved=File.ReadAllText(path);
        Check(saved.Contains("warpDivisors = 1,1,1,4,8,16 // my list"),"Warp list comments");
        Check(data["QUALITY/FAST/warpDivisors"]=="1,2,8,16,32,32","Independent FAST edit");
        foreach (string bad in new[]{"1,1,4,8,16","1,1,1,4,8,16,16","1,1,3,4,8,16","1,1,0,4,8,16",
                                    "1,1,1,4,8,64","1,1,,4,8,16","1,1,1.5,4,8,16"}) {
            edits["QUALITY/CUSTOM/warpDivisors"]=bad;
            try {
                Dictionary<string,string> unused;
                defaults.Apply(path,data,edits,true,out unused);
                throw new Exception("Invalid warpDivisors accepted "+bad);
            } catch (FormatException) {}
            Check(File.ReadAllText(path)==saved,"Bad warp list changed settings");
        }
        Check(data["KERBIN/cloudScale"]=="1" && earth.scale==2 && earth.steps==32 &&
              data["QUALITY/CUSTOM/steps"]=="36" && data["QUALITY/FAST/steps"]=="27","Scoped inserts");
        // Upgrade a settings file that predates the editable ULTRA section.
        edits=new Dictionary<string,string>(data);
        edits[SettingsFile.Selection]="ULTRA";
        edits["QUALITY/ULTRA/flightDivisor"]="2";
        edits["QUALITY/ULTRA/mapDivisor"]="3";
        edits["QUALITY/ULTRA/steps"]="112";
        edits["QUALITY/ULTRA/sunlightProbes"]="24";
        edits["QUALITY/ULTRA/cameraTermination"]="0.005";
        defaults.Apply(path,data,edits,true,out data);
        saved=File.ReadAllText(path);
        data=new SettingsFile(saved).WithDefaults(defaults);
        earth=new Profile(data,true);
        Check(earth.preset=="ULTRA","ULTRA saved");
        earth.SetQuality(frame,true,false,false);
        Check(frame[28]==3,"ULTRA map edit");
        earth.SetQuality(frame,false,true,true);
        Check(frame[28]==1 && frame[25]==160 && frame[34]==32 && frame[35]==.012f,"Fixed F1 override");
        earth.SetQuality(frame,false,false,false);
        Check(frame[28]==2 && frame[25]==112 && frame[34]==24 && frame[35]==.005f,"Restore ULTRA after F1");
        edits=new Dictionary<string,string>(data);
        edits[SettingsFile.Selection]="HIGH";
        edits["QUALITY/ULTRA/sunlightProbes"]="33";
        try {
            Dictionary<string,string> unused;
            defaults.Apply(path,data,edits,true,out unused);
            throw new Exception("Invalid hidden ULTRA accepted");
        } catch (FormatException) {}
        Check(saved==File.ReadAllText(path),"Invalid ULTRA changed settings");
        edits=new Dictionary<string,string>(data);
        edits["QUALITY/CUSTOM/steps"]="8";
        try {
            Dictionary<string,string> unused;
            defaults.Apply(path,data,edits,true,out unused);
            throw new Exception("Invalid hidden preset accepted");
        } catch (FormatException) {}
        Check(saved==File.ReadAllText(path),"Invalid edit changed settings");
        File.Delete(path);
        File.WriteAllText(Path.Combine(root,"rss.cfg"),"ASVC\n{\n divisor = 3\n replayLow = 3000\n replayMid = 5555\n orbitLightMip30End = 700\n earthWeather = 0\n}\n");
        File.WriteAllText(Path.Combine(root,"rss_default.cfg"),"ASVC\n{\n divisor = 2\n replayLow = 3000\n replayMid = 11500\n}\n");
        File.WriteAllText(Path.Combine(root,"home.cfg"),"ASVC\n{\n scale = 3\n divisor = 1\n}\n");
        data=SettingsFile.Open(path,defaults,true).WithDefaults(defaults);
        earth=new Profile(data,true);
        Check(earth.divisor==3 && earth.replayLow==2500 && earth.replayMid==5555 && earth.orbitDetail[7]==700 &&
              new Profile(data,false).scale==3,"Migration");
        Directory.Delete(root,true);
        Console.WriteLine("Settings checks passed");
    }
}
