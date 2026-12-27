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
        Check(kerbin.replayMid==5550 && kerbin.weatherLongitude==174 && earth.replayMid==6500 &&
              earth.weatherLongitude==0 && earth.orbitDetail[15]==1480,"Planet selection");
        float[] frame=new float[36];
        float[][] expected={
            new float[]{1,1,160,32,.012f},new float[]{1,1,64,12,.02f},
            new float[]{2,1,32,8,.03f},new float[]{3,2,24,3,.04f},new float[]{4,4,16,1,.1f}
        };
        for(int i=0;i<SettingsFile.Presets.Length;i++) {
            string name=SettingsFile.Presets[i];
            data[SettingsFile.Selection]=name.Substring(0,1)+name.Substring(1).ToLowerInvariant();
            var profile=new Profile(data,true);
            Check(profile.preset==name,"Case insensitive "+name);
            if (name=="NONE") continue;
            var row=expected[i];
            profile.SetQuality(frame,false,true,true);
            Check(frame[28]==1 && frame[25]==160 && frame[34]==32 && frame[35]==.012f,"F1");
            profile.SetQuality(frame,false,false,false);
            Check(frame[28]==row[0] && frame[25]==row[2] && frame[34]==row[3] && frame[35]==row[4],name);
            profile.SetQuality(frame,true,false,false);
            Check(frame[28]==row[1],name+" map");
        }
        Check(File.ReadAllText(path)==template,"Screenshot changed file");
        string partial="ASVC\n{\n    QUALITY\n    {\n        preset = bALanCed // keep\n    }\n}\n";
        File.WriteAllText(path,partial);
        var original=SettingsFile.Open(path,defaults,true).WithDefaults(defaults);
        Check(original[SettingsFile.Selection]=="BALANCED" && File.ReadAllText(path)==partial,"Fallback");
        var edits=new Dictionary<string,string>(original);
        edits["EARTH/cloudScale"]="2";
        edits["QUALITY/CUSTOM/steps"]="36";
        edits["QUALITY/CUSTOM/flightDivisor"]="3";
        edits["QUALITY/FAST/steps"]="27";
        File.AppendAllText(path,"// external edit\n");
        earth=defaults.Apply(path,original,edits,true,out data);
        string saved=File.ReadAllText(path);
        Check(saved.Contains("preset = BALANCED // keep") && saved.Contains("// external edit"),"Comments and casing");
        data=new SettingsFile(saved).WithDefaults(defaults);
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
