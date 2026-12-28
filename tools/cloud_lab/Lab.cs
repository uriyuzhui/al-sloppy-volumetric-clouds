using System;
using System.IO;
using System.Linq;
using System.Drawing;
using System.Drawing.Imaging;
using System.Windows.Forms;
using System.Runtime.InteropServices;
using System.Globalization;
using System.Diagnostics;

class Lab : Form {
    [DllImport("CloudGpu.dll")] static extern IntPtr Init(byte[] shader,int size,byte[] noise,int warp);
    [DllImport("CloudGpu.dll")] static extern IntPtr Draw(int w,int h,float[] parameters,IntPtr pixels);
    static void Check(IntPtr error) {
        if(error!=IntPtr.Zero) throw new Exception(Marshal.PtrToStringAnsi(error));
    }
    static byte[] Resource(string name) {
        using(var stream=typeof(Lab).Assembly.GetManifestResourceStream(name))
        using(var reader=new BinaryReader(stream)) return reader.ReadBytes((int)stream.Length);
    }

    const int SunProbes = 28; // Formerly reserved for transient render width.
    static float[] Defaults() {
        var a=new float[128];
        new float[]{ 0,10,1.95f,Flight.Steps, -50,38,6,2,
            .76f,.65f,.35f,1.3f, -.23f,.18f,.27f,.093f,
            1,1,1,.065f, .24f,.87f,.61f,0, 0,4,0,0 }.CopyTo(a,0);
        a[SunProbes]=Flight.SunProbes;
        for(int i=32;i<128;i+=8) {
            a[i+3]=1;
            a[i+4]=a[i+5]=a[i+6]=i<64?1:.34f;
            if(i>=64) {
                double angle=(i-64)*Math.PI/32;
                a[i]=(float)Math.Round(.94*Math.Cos(angle),2);
                a[i+1]=(float)Math.Round(.78*Math.Sin(angle),2);
                a[i+2]=.56f;
            }
        }
        return a;
    }
    float[] p=Defaults();
    readonly PictureBox canvas=new PictureBox { Dock=DockStyle.Fill, SizeMode=PictureBoxSizeMode.Zoom,
        BackColor=Color.FromArgb(17,24,35), Cursor=Cursors.Hand };
    readonly Label status=new Label { Dock=DockStyle.Bottom, Height=32,TextAlign=ContentAlignment.MiddleCenter };
    readonly TabControl tabs=new TabControl { Dock=DockStyle.Right,Width=364 };
    readonly ComboBox mode=Combo(), stage=Combo();
    readonly Bitmap preview=new Bitmap(2560/Flight.Divisor,1440/Flight.Divisor,PixelFormat.Format32bppArgb);
    readonly Stopwatch interval=new Stopwatch();
    long drawTicks;
    int frames;
    [StructLayout(LayoutKind.Sequential)]
    struct NativeMessage {
        public IntPtr hwnd;
        public uint message;
        public UIntPtr wParam;
        public IntPtr lParam;
        public uint time;
        public Point pt;
        public uint reserved;
    }
    [DllImport("user32.dll", EntryPoint="PeekMessageW")]
    static extern bool PeekMessage(out NativeMessage msg,IntPtr hwnd,uint first,uint last,uint remove);
    readonly string[] names={"Head","Shoulder","Tip","Bud"};
    bool updating;
    int Selected { get { return (int)p[26]; } }
    int Index { get { return 32+8*Selected; } }
    static ComboBox Combo() { return new ComboBox { DropDownStyle=ComboBoxStyle.DropDownList }; }
    static void Put(Control parent,Control item,int x,int y,int w,int h=28) {
        item.SetBounds(x,y,w,h);
        parent.Controls.Add(item);
    }
    static Button ActionButton(Control parent,string label,int x,int y,int w,Action action) {
        var b=new Button { Text=label,UseVisualStyleBackColor=true };
        Put(parent,b,x,y,w,31);
        b.Click+=delegate { action(); };
        return b;
    }
    void Slider(Control tab,string label,int i,int y,float min,float max,int digits=2) {
        int scale=(int)Math.Pow(10,digits);
        var value=new NumericUpDown { DecimalPlaces=digits,Minimum=(decimal)min,Maximum=(decimal)max,
            Increment=1m/scale,Value=(decimal)p[i] };
        var bar=new TrackBar { Minimum=(int)Math.Round(min*scale),Maximum=(int)Math.Round(max*scale),
            Value=(int)Math.Round(p[i]*scale),TickStyle=TickStyle.None,AutoSize=false };
        Put(tab,new Label {Text=label,TextAlign=ContentAlignment.MiddleLeft},8,y,101);
        Put(tab,bar,109,y+2,137,26);
        Put(tab,value,251,y+2,78);
        bar.Scroll+=delegate { value.Value=(decimal)bar.Value/scale; };
        value.ValueChanged+=delegate {
            p[i]=(float)value.Value;
            bar.Value=(int)Math.Round(value.Value*scale);
        };
    }
    void Toggle(Control tab,string label,int i,int x,int y) {
        var box=new CheckBox {Text=label,Checked=p[i]>0};
        Put(tab,box,x,y,150);
        box.CheckedChanged+=delegate { p[i]=box.Checked?1:0; };
    }
    void RefreshLobes() {
        updating=true;
        var tab=tabs.TabPages[0];
        tab.SuspendLayout();
        while(tab.Controls.Count>0) tab.Controls[0].Dispose();
        var list=Combo();
        Put(tab,list,10,16,178);
        for(int i=0;i<p[25];i++) list.Items.Add(i<4?names[i]:"Custom "+(i-3));
        list.SelectedIndex=Selected;
        list.SelectedIndexChanged+=delegate { p[26]=list.SelectedIndex; RefreshLobes(); };
        ActionButton(tab,"+ Add",194,12,65,delegate {
            p[26]=p[25]++;
            Array.Copy(Defaults(),Index,p,Index,8);
            RefreshLobes();
        }).Enabled=p[25]<12;
        ActionButton(tab,"Delete",261,12,72,delegate {
            Array.Copy(p,Index+8,p,Index,128-Index-8);
            p[25]--; p[26]=Math.Min(p[26],p[25]-1);
            RefreshLobes();
        }).Enabled=Selected>=4;
        Toggle(tab,"Enabled",Index+3,12,52);
        Toggle(tab,"Solo selected",27,176,52);
        for(int i=0;i<3;i++) {
            Slider(tab,"Offset "+"XYZ"[i],Index+i,96+i*38,-2,2);
            Slider(tab,(Selected<4?"Scale ":"Radius ")+"XYZ"[i],Index+4+i,224+i*38,.03f,3);
        }
        Slider(tab,"Rotation (deg)",Index+7,350,-180,180,0);
        ActionButton(tab,"Reset selected",10,398,150,delegate {
            Array.Copy(Defaults(),Index,p,Index,8); RefreshLobes();
        });
        Put(tab,new Label {Text=(Selected<4?
            "Offsets use the original lobe radii. Tip and bud inherit the generated head before edits.":
            "Custom lobes use cloud coordinates after warping. Z runs from 0 at base to 1.13 at the cap.")+
            "\n\nIn Lobe ID the selected lobe is gold. Solo reveals buried shapes."},12,451,312,130);
        tab.ResumeLayout();
        updating=false;
    }
    void Populate() {
        updating=true;
        mode.SelectedIndex=(int)p[24];
        for(int i=1;i<4;i++) {
            var page=tabs.TabPages[i];
            while(page.Controls.Count>0) page.Controls[0].Dispose();
        }
        var shape=tabs.TabPages[1];
        string[] labels={"Vigor","Width trait","Branch","Height","Bend X","Bend Y","Bend Z"};
        for(int i=0;i<7;i++) Slider(shape,labels[i],8+i,16+i*39,i<3?0:i==3?.3f:-.5f,i<3?1:i==3?3:.5f);
        Put(shape,new Label { Text="These replace the generated cell traits. Width affects shoulder reach. Bend changes the branch layout and curvature." },12,312,308,100);
        var noise=tabs.TabPages[2];
        Slider(noise,"Frequency",15,16,.001f,.5f,3);
        Slider(noise,"Warp",16,55,0,3);
        Slider(noise,"Broad folds",17,94,0,3);
        Slider(noise,"Fine erosion",18,133,0,3);
        Slider(noise,"Edge width",19,172,.001f,.3f,3);
        for(int i=0;i<3;i++) Slider(noise,"Phase "+"XYZ"[i],20+i,224+i*39,-4,4,3);
        Put(noise,new Label {Text="The top stage selector previews a subset of these settings. Scenes save all stages. PNG export uses the current preview."},12,418,305,100);
        ActionButton(noise,"Restore detail",165,366,151,delegate { p[16]=p[17]=p[18]=1; Populate(); });
        var view=tabs.TabPages[3];
        Slider(view,"Orbit (deg)",0,16,-180,180,0);
        Slider(view,"Pitch (deg)",1,55,-90,90,0);
        Slider(view,"View span",2,94,.3f,6);
        Slider(view,"Ray steps",3,133,16,256,0);
        Slider(view,"Sunlight probes",SunProbes,172,1,64,0);
        Slider(view,"Sun angle",4,211,-180,180,0);
        Slider(view,"Sun height",5,250,-90,90,0);
        Slider(view,"Extinction",6,289,.1f,20);
        Slider(view,"Shadow",7,328,0,10);
        Slider(view,"Slice depth",23,379,-2,2);
        ActionButton(view,"Front slice",10,429,148,delegate { p[0]=p[1]=p[23]=0;p[24]=3; Populate(); });
        ActionButton(view,"Top slice",165,429,148,delegate { p[0]=p[23]=0;p[1]=90;p[24]=3; Populate(); });
        RefreshLobes();
    }
    static void Render(float[] scene,Bitmap bitmap,int stageIndex=3) {
        int w=bitmap.Width,h=bitmap.Height;
        var args=(float[])scene.Clone();
        for(int i=stageIndex;i<3;i++) args[16+i]=0;
        var data=bitmap.LockBits(new Rectangle(0,0,w,h),ImageLockMode.WriteOnly,bitmap.PixelFormat);
        try { Check(Draw(w,h,args,data.Scan0)); }
        finally { bitmap.UnlockBits(data); }
    }
    void PaintScene() {
        if(!interval.IsRunning) interval.Start();
        long start=Stopwatch.GetTimestamp();
        Render(p,preview,stage.SelectedIndex);
        drawTicks+=Stopwatch.GetTimestamp()-start;
        canvas.Refresh();
        frames++;
        double seconds=interval.Elapsed.TotalSeconds;
        if(seconds<.5) return;
        // PictureBox.Zoom preserves aspect ratio inside the resizable canvas.
        float zoom=Math.Min((float)canvas.ClientSize.Width/preview.Width,
                            (float)canvas.ClientSize.Height/preview.Height);
        status.Text=String.Format("{0:F1} FPS  |  {1:F2} ms/frame  |  {2:F2} ms draw + readback  |  {3}x{4} render  |  {5}x{6} display  |   {7} steps",
            frames/seconds,seconds*1000/frames,drawTicks*1000.0/Stopwatch.Frequency/frames,
            preview.Width,preview.Height,(int)(preview.Width*zoom),(int)(preview.Height*zoom),p[3]);
        ResetMeter();
    }
    void ResetMeter() {
        interval.Reset();
        drawTicks=frames=0;
    }
    void OnIdle(object sender,EventArgs e) {
        NativeMessage msg;
        while(Visible && Enabled && WindowState!=FormWindowState.Minimized &&
              !PeekMessage(out msg,IntPtr.Zero,0,0,0)) PaintScene();
    }
    void Orbit(int dx,int dy) {
        p[0]=(p[0]-dx*.5f+540)%360-180;
        p[1]=Math.Max(-90,Math.Min(90,p[1]+dy*.5f));
    }
    static void Save(string path,float[] scene) {
        File.WriteAllLines(path,new[]{"ASVC Cloud Lab 1"}.Concat(scene.Select(v=>v.ToString("R",CultureInfo.InvariantCulture))));
    }
    static float[] LoadScene(string path) {
        var lines=File.ReadAllLines(path);
        if(lines.Length!=129 || lines[0]!="ASVC Cloud Lab 1") throw new FormatException("Unknown scene format.");
        var a=lines.Skip(1).Select(v=>float.Parse(v,CultureInfo.InvariantCulture)).ToArray();
        if(a[SunProbes]==0) a[SunProbes]=Flight.SunProbes; // Older scenes.
        if(a[SunProbes]<1 || a[SunProbes]>64 || a[SunProbes]!=(int)a[SunProbes] ||
           a.Any(v=>!(Math.Abs(v)<=256)) || a[24]<0 || a[24]>4 || a[25]<4 || a[25]>12 ||
           a[26]<0 || a[26]>=a[25] || a.Skip(24).Take(4).Any(v=>v!=(int)v))
            throw new FormatException("Invalid scene settings.");
        for(int i=32;i<128;i+=8)
            if(a.Skip(i).Take(3).Any(v=>Math.Abs(v)>2) || a.Skip(i+4).Take(3).Any(v=>v<.03f || v>3)
                || Math.Abs(a[i+7])>180) throw new FormatException("Invalid lobe.");
        return a;
    }
    void FileAction(int action) {
        using(FileDialog dlg=action==0?(FileDialog)new OpenFileDialog():new SaveFileDialog()) {
            dlg.Filter=action==2?"PNG image|*.png":"Cloud Lab scene|*.cloud";
            if(dlg.ShowDialog()!=DialogResult.OK) return;
            var old=p;
            try {
                if(action==0) { p=LoadScene(dlg.FileName); stage.SelectedIndex=3; Populate(); }
                if(action==1) Save(dlg.FileName,p);
                if(action==2) using(var b=new Bitmap(1920,1080)) {
                    Render(p,b,stage.SelectedIndex);
                    b.Save(dlg.FileName,ImageFormat.Png);
                }
            } catch(Exception e) { p=old; Populate(); MessageBox.Show(e.Message); }
        }
    }
    Lab() {
        Font=new Font("Segoe UI",9);
        Text="ASVC    /    Cloud Lab     ·     Replay cumulus";
        ClientSize=new Size(1280,740);
        MinimumSize=new Size(980,630);
        StartPosition=FormStartPosition.CenterScreen;
        var top=new Panel {Dock=DockStyle.Top,Height=50};
        Controls.Add(canvas); Controls.Add(status); Controls.Add(tabs); Controls.Add(top);
        foreach(string title in new[]{"Lobes","Growth","Noise","View & light"})
            tabs.TabPages.Add(new TabPage(title) {AutoScroll=true,UseVisualStyleBackColor=true});
        Put(top,mode,10,12,152);
        mode.Items.AddRange(new[]{"Lit preview","Opacity","Lobe ID","Density slice","Sun visibility"});
        mode.SelectedIndexChanged+=delegate {
            if(updating) return;
            p[24]=mode.SelectedIndex;
            if(p[24]==3) tabs.SelectedIndex=3;
        };
        ActionButton(top,"Open",177,8,72,delegate { FileAction(0); });
        ActionButton(top,"Save as",252,8,76,delegate { FileAction(1); });
        ActionButton(top,"Export PNG",331,8,108,delegate { FileAction(2); });
        ActionButton(top,"Fit view",454,8,84,delegate {
            Array.Copy(Defaults(),p,3); p[30]=p[31]=0; Populate();
        });
        ActionButton(top,"Reset all",541,8,86,delegate {
            if(MessageBox.Show("Discard current edits?","Cloud Lab",MessageBoxButtons.OKCancel)==DialogResult.OK)
                { p=Defaults(); stage.SelectedIndex=3; Populate(); }
        });
        Put(top,stage,640,12,173);
        stage.Items.AddRange(new[]{"1    Base lobes","2    + Domain warp","3    + Broad folds","4    + Fine erosion (all)"});
        stage.SelectedIndex=3;
        Point last=Point.Empty;
        canvas.MouseDown+=delegate(object sender,MouseEventArgs e) { last=e.Location; canvas.Focus(); };
        canvas.MouseMove+=delegate(object sender,MouseEventArgs e) {
            if(e.Button==MouseButtons.None) return;
            int dx=e.X-last.X,dy=e.Y-last.Y;
            last=e.Location;
            if(e.Button==MouseButtons.Right) {
                float scale=p[2]/Math.Max(1,Math.Min(canvas.Height,canvas.Width*9/16));
                p[30]-=dx*scale; p[31]+=dy*scale;
            } else {
                Orbit(dx,dy);
            }
        };
        canvas.MouseUp+=delegate { Populate(); };
        canvas.MouseWheel+=delegate(object sender,MouseEventArgs e) {
            p[2]=Math.Max(.3f,Math.Min(6,p[2]*(e.Delta>0?.9f:1.11111f))); Populate();
        };
        canvas.Image=preview;
        status.Text="Measuring FPS...";
        Shown+=delegate { Application.Idle+=OnIdle; };
        FormClosed+=delegate { Application.Idle-=OnIdle; canvas.Image=null; preview.Dispose(); };
        Resize+=delegate { ResetMeter(); };
        EnabledChanged+=delegate { ResetMeter(); };
        Populate();
    }
    static void Test(string folder) {
        Directory.CreateDirectory(folder);
        Application.EnableVisualStyles();
        using(var form=new Lab()) {
            form.Show();
            for(int i=0;i<4;i++) {
                form.stage.SelectedIndex=i;
                form.PaintScene();
            }
            form.Orbit(10,8);
            if(form.p[0]!=-5 || form.p[1]!=14) throw new Exception("Orbit inversion failed");
            form.Orbit(-10,-8);
            var panel=form.tabs.TabPages[0];
            panel.Controls.OfType<Button>().Single(b=>b.Text=="+ Add").PerformClick();
            if(form.Selected!=4) throw new Exception("Add failed");
            panel.Controls.OfType<NumericUpDown>().First().Value=.94m;
            panel.Controls.OfType<CheckBox>().Last().Checked=true;
            if(form.p[64]!=.94f || form.p[27]!=1) throw new Exception("Control binding failed");
            panel.Controls.OfType<Button>().Single(b=>b.Text=="Delete").PerformClick();
            if(form.p[25]!=4) throw new Exception("Delete failed");
            panel.Controls.OfType<ComboBox>().Single().SelectedIndex=2;
            if(form.Selected!=2) throw new Exception("Selection failed");
            form.p=Defaults();
            form.Populate();
            form.tabs.SelectedIndex=3;
            var probes=form.tabs.SelectedTab.Controls.OfType<NumericUpDown>().Single(v=>v.Maximum==64);
            probes.Value=64;
            if(form.p[SunProbes]!=64 || form.p[3]!=Flight.Steps) throw new Exception("Sunlight probes binding failed");
            probes.Value=Flight.SunProbes;
            form.ResetMeter();
            var readings=new System.Collections.Generic.List<string>();
            form.status.TextChanged+=delegate { readings.Add(form.status.Text); };
            var initialSize=form.Size;
            bool small=false;
            using(var timer=new Timer { Interval=1600 }) {
                timer.Tick+=delegate {
                    if(form.p[3]!=Flight.Steps) {
                        timer.Stop();
                        form.Close();
                        return;
                    }
                    using(var shot=new Bitmap(form.Width,form.Height)) {
                        form.DrawToBitmap(shot,new Rectangle(Point.Empty,form.Size));
                        shot.Save(Path.Combine(folder,small?"small.png":"window.png"),ImageFormat.Png);
                    }
                    if(!small) {
                        small=true;
                        form.Size=form.MinimumSize;
                        return;
                    }
                    form.Size=initialSize;
                    form.p[3]=Flight.Steps*2;
                    form.ResetMeter();
                };
                timer.Start();
                Application.Run(form);
            }
            File.WriteAllLines(Path.Combine(folder,"fps.txt"),readings);
            if(!readings.Any(r=>r.EndsWith("|   "+Flight.Steps+" steps")) ||
               !readings.Any(r=>r.EndsWith("|   "+(Flight.Steps*2)+" steps"))) throw new Exception("FPS meter stalled");
        }
        var a=Defaults();
        Save(Path.Combine(folder,"default.cloud"),a);
        if(!a.SequenceEqual(LoadScene(Path.Combine(folder,"default.cloud")))) throw new Exception("Scene mismatch");
        string probePath=Path.Combine(folder,"sun.cloud");
        a[SunProbes]=0;
        Save(probePath,a);
        if(LoadScene(probePath)[SunProbes]!=Flight.SunProbes) throw new Exception("Legacy probe default failed");
        var sun=Defaults();
        new float[]{-106,28,1.75f,256,0,0,6,1}.CopyTo(sun,0);
        foreach(int n in new[]{8,64}) {
            sun[SunProbes]=n;
            Save(probePath,sun);
            var loaded=LoadScene(probePath);
            if(!sun.SequenceEqual(loaded)) throw new Exception("Sunlight probe scene mismatch");
            using(var image=new Bitmap(960,540)) {
                Render(loaded,image,0);
                image.Save(Path.Combine(folder,"sun"+n+".png"),ImageFormat.Png);
            }
        }
        // Reproduce the shallow-angle contour artifact without changing user defaults.
        var stress=Defaults();
        stress[1]=18; stress[2]=1.75f; stress[3]=24;
        stress[6]=20; stress[7]=6; stress[19]=.005f;
        string path=Path.Combine(folder,"banding.cloud");
        Save(path,stress);
        if(!stress.SequenceEqual(LoadScene(path))) throw new Exception("Sampling fixture mismatch");
        using(var image=new Bitmap(960,540)) {
            Render(LoadScene(path),image);
            image.Save(Path.Combine(folder,"banding.png"),ImageFormat.Png);
        }
        var results=new System.Text.StringBuilder();
        for(int i=0;i<8;i++) {
            a[24]=i<5?i:0;
            if(i==5) a[16]=a[17]=a[18]=0;
            if(i==6) {
                a=Defaults(); a[25]=5; a[26]=4;
                Save(Path.Combine(folder,"custom.cloud"),a);
                a=LoadScene(Path.Combine(folder,"custom.cloud"));
            }
            if(i==7) a[27]=1;
            var clock=Stopwatch.StartNew();
            using(var b=new Bitmap(640,360)) {
                Render(a,b);
                results.AppendLine(i+" "+clock.ElapsedMilliseconds+" ms");
                b.Save(Path.Combine(folder,i+".png"),ImageFormat.Png);
            }
        }
        File.WriteAllText(Path.Combine(folder,"times.txt"),results.ToString());
    }
    [STAThread] static int Main(string[] args) {
        bool test=args.Length>=2 && args[0]=="--test";
        try {
            var src=Resource("shader");
            Check(Init(src,src.Length,Resource("billow"),args.Contains("--warp")?1:0));
            if(test) Test(args[1]);
            else { Application.EnableVisualStyles(); Application.Run(new Lab()); }
            return 0;
        } catch(Exception e) {
            if(test) File.WriteAllText(args[1]+".log",e.ToString());
            else MessageBox.Show(e.ToString(),"Cloud Lab");
            return 1;
        }
    }
}
