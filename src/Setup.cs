using System;
using System.IO;
using System.IO.Compression;
using System.Diagnostics;
using System.Reflection;
using System.Windows.Forms;
using System.Drawing;
using System.Threading.Tasks;
[assembly: AssemblyTitle("MovPlay セットアップ")]
[assembly: AssemblyProduct("MovPlay")]
class Setup : Form {
    string app = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),"MovPlay");
    Button install = new Button(), remove = new Button();
    Label status = new Label();
    bool busy;
    const string PlayerId="Microsoft.ZuneMusic_8wekyb3d8bbwe!Microsoft.ZuneMusic";
    static bool NativeMov() {
        try {
            string prog=Microsoft.Win32.Registry.GetValue(@"HKEY_CURRENT_USER\Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\.mov\UserChoice","ProgId",null) as string;
            if(String.IsNullOrEmpty(prog)) return false;
            string id=Microsoft.Win32.Registry.GetValue(@"HKEY_CLASSES_ROOT\"+prog+@"\Application","AppUserModelID",null) as string;
            return String.Equals(id,PlayerId,StringComparison.OrdinalIgnoreCase);
        } catch (System.Security.SecurityException) { return false; }
          catch (UnauthorizedAccessException) { return false; }
    }
    static string SettingsUri() {
        return "ms-settings:defaultapps?registeredAUMID="+Uri.EscapeDataString(PlayerId);
    }
    CheckBox defaults=new CheckBox();
    Setup() {
        Text="MovPlay セットアップ（"+(Environment.Is64BitOperatingSystem?"64":"32")+" ビット）";
        Font=new Font("Yu Gothic UI",10);
        AutoScaleMode=AutoScaleMode.Dpi;
        ClientSize=new Size(540,315);
        FormBorderStyle=FormBorderStyle.FixedDialog;
        MaximizeBox=false;
        StartPosition=FormStartPosition.CenterScreen;
        var heading=new Label {Text="MovPlay",Font=new Font(Font.FontFamily,18,FontStyle.Bold),Bounds=new Rectangle(22,14,490,44)};
        var info=new Label {Bounds=new Rectangle(24,65,496,135),Text=
            "純正プレーヤーの「開く」を MovPlay 経由にし、動画メニューとサムネイルを登録します。\r\n\r\n"+
            "本体と FFmpeg はユーザーごとに保存します。PC 内配信には管理者の確認が出る場合があります。許可しない場合は MP4 に変換後、再生します。"};
        defaults.Bounds=new Rectangle(24,207,494,48);
        defaults.Text="完了後に MOV の既定アプリ設定を開く";
        defaults.Checked=defaults.Visible=!NativeMov();
        status.Bounds=defaults.Bounds;
        status.Visible=false;
        remove.Enabled=File.Exists(Path.Combine(app,"MovPlay.exe"));
        install.Text=remove.Enabled?"再インストール":"インストール";
        install.Bounds=new Rectangle(270,260,132,36);
        remove.Text="アンインストール";
        remove.Bounds=new Rectangle(24,260,152,36);
        var cancel=new Button {Text="閉じる",Bounds=new Rectangle(410,260,106,36)};
        cancel.Click+=(o,e)=>Close();
        CancelButton=cancel;
        Controls.AddRange(new Control[]{heading,info,defaults,status,install,remove,cancel});
        install.Click+=async (o,e)=>await Run(false);
        remove.Click+=async (o,e)=>await Run(true);
        FormClosing+=(o,e)=>e.Cancel=busy;
        Shown+=(o,e)=>{
            if(remove.Enabled && Convert.ToString(Microsoft.Win32.Registry.GetValue(MovPlayKey,"ThumbResetPending",0))=="1")AskRestart(true);
        };
    }
    async Task Run(bool uninstall) {
        if(busy)return;
        string action=uninstall?remove.Text:install.Text;
        if(MessageBox.Show(this,uninstall?"MovPlay と変換キャッシュを削除し、登録を解除しますか？":"上記の変更を適用して "+action+" しますか？",Text,MessageBoxButtons.YesNo,MessageBoxIcon.Question,MessageBoxDefaultButton.Button2)!=DialogResult.Yes)return;
        busy=true;
        defaults.Visible=false;
        status.Visible=true;
        foreach(Control c in Controls)if(c is Button)c.Enabled=false;
        status.Text="ファイルを展開して検証しています…";
        var progress=new Progress<string>(s=>status.Text=s);
        try {
            await Task.Run(()=>ProcessPackage(false,uninstall,null,progress));
            if(uninstall)MessageBox.Show(this,"登録解除が完了しました。使用中のファイルは次回のログイン時に削除されます。",Text);
            else {
                string msg=Convert.ToString(Microsoft.Win32.Registry.GetValue(@"HKEY_CURRENT_USER\Software\MovPlay","Stream",0))=="1"?"PC 内の配信が有効です。":"MP4 への変換後に再生します。";
                bool open=defaults.Checked && !NativeMov();
                if(open)msg+="\r\n\r\n「OK」で設定を開きます。.mov の既定を純正の「メディア プレーヤー」にしてください。";
                MessageBox.Show(this,msg,"インストール完了",MessageBoxButtons.OK,MessageBoxIcon.Information);
                if(open) {
                    try { Process.Start(new ProcessStartInfo(SettingsUri()){UseShellExecute=true}); }
                    catch(System.ComponentModel.Win32Exception) {
                        MessageBox.Show(this,"設定 → アプリ → 既定のアプリで .mov を検索してください。","設定を開けませんでした");
                    }
                }
                AskRestart(false);
            }
        } catch(Exception ex){MessageBox.Show(this,ex.Message,Text,MessageBoxButtons.OK,MessageBoxIcon.Error);}
        finally {busy=false;Close();}
    }
    const string MovPlayKey=@"HKEY_CURRENT_USER\Software\MovPlay";
    static string ThumbCacheDir() {
        return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),@"Microsoft\Windows\Explorer");
    }
    // Windows が覚えている縮小画像（thumbcache_*.db）を消す。エクスプローラーが使用中なので止めてから消す。
    // Windows はエクスプローラーをすぐ起動し直すため、消えるまで数回くり返す。全部消えたら true。
    internal static bool DeleteThumbCache(string dir,Action stopShell) {
        for(int n=0;n<10;n++){
            stopShell();
            bool left=false;
            foreach(string f in Directory.GetFiles(dir,"thumbcache_*.db")){
                try { File.Delete(f); }
                catch(IOException) { left=true; }
                catch(UnauthorizedAccessException) { left=true; }
            }
            if(!left)return true;
            System.Threading.Thread.Sleep(700);
        }
        return false;
    }
    // この画面と同じログインのエクスプローラーだけを止める（ほかのユーザーのものには触れない）
    static void StopShell() {
        int session=Process.GetCurrentProcess().SessionId;
        foreach(var p in Process.GetProcessesByName("explorer")){
            using(p){
                if(p.SessionId!=session)continue;
                try { p.Kill(); p.WaitForExit(5000); }
                catch(InvalidOperationException) {}
                catch(System.ComponentModel.Win32Exception) {}
            }
        }
    }
    static void StartShellIfMissing() {
        int session=Process.GetCurrentProcess().SessionId;
        foreach(var p in Process.GetProcessesByName("explorer")) using(p) if(p.SessionId==session) return;
        Process.Start(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows),"explorer.exe")).Dispose();
    }
    internal static ProcessStartInfo RestartCommand() {
        return new ProcessStartInfo(Path.Combine(Environment.SystemDirectory,"shutdown.exe"),"/r /t 0"){UseShellExecute=false,CreateNoWindow=true};
    }
    // インストールの最後に再起動を選んでもらう。「あとで」なら何もせず、次にセットアップを開いたときにもう一度聞く
    void AskRestart(bool again) {
        string q=(again?"前回のインストール後のサムネイル更新がまだ済んでいません。\r\n\r\n":"")+
            "サムネイルを新しくするため、PC の再起動をおすすめします。\r\n"+
            "「はい」を押すと、Windows が覚えている縮小画像を消して、すぐに再起動します。写真などの縮小画像も、フォルダーを開いたときに作り直されます。\r\n\r\n"+
            "保存していない作業があれば、先に保存して閉じてください。あとで再起動する場合は「いいえ」を押してください。\r\n\r\n"+
            "今すぐ再起動しますか？";
        if(MessageBox.Show(this,q,"再起動",MessageBoxButtons.YesNo,MessageBoxIcon.Question,MessageBoxDefaultButton.Button2)!=DialogResult.Yes){
            Microsoft.Win32.Registry.SetValue(MovPlayKey,"ThumbResetPending",1,Microsoft.Win32.RegistryValueKind.DWord);
            return;
        }
        bool cleared=false;
        try { cleared=DeleteThumbCache(ThumbCacheDir(),StopShell); }
        catch(IOException) {}
        catch(UnauthorizedAccessException) {}
        Microsoft.Win32.Registry.SetValue(MovPlayKey,"ThumbResetPending",cleared?0:1,Microsoft.Win32.RegistryValueKind.DWord);
        try { Process.Start(RestartCommand()).Dispose(); }
        catch(System.ComponentModel.Win32Exception) {
            StartShellIfMissing();
            MessageBox.Show(this,"再起動を始められませんでした。スタート メニューから再起動してください。",Text,MessageBoxButtons.OK,MessageBoxIcon.Warning);
        }
    }
    // Invert the build-time address transform before hashing the original archive.
    static void RestoreOffsets(FileStream file,int length) {
        byte[] buf=new byte[65536];
        for(int start=0;start<length;start+=buf.Length){
            file.Position=start;
            int n=Math.Min(buf.Length,length-start);
            for(int at=0;at<n;){
                int got=file.Read(buf,at,n-at);
                if(got==0)throw new EndOfStreamException();
                at+=got;
            }
            bool changed=false;
            for(int i=0;i+4<n;i++){
                if(buf[i]!=232 && buf[i]!=233)continue;
                if(buf[i+4]!=0 && buf[i+4]!=255){i+=4;continue;}
                int v=BitConverter.ToInt32(buf,i+1)-start-i-5;
                buf[i+1]=(byte)v;
                buf[i+2]=(byte)(v>>8);
                buf[i+3]=(byte)(v>>16);
                buf[i+4]=(byte)((v & 0x1000000)==0?0:255);
                changed=true;
                i+=4;
            }
            if(changed){file.Position=start;file.Write(buf,0,n);}
        }
    }
    static void Extract(string dir,bool x64) {
            string prefix=x64?"x64/":"x86/";
            using(var stream=Assembly.GetExecutingAssembly().GetManifestResourceStream("package"))
            using(var reader=new BinaryReader(stream))
            using(var temp=new FileStream(Path.Combine(dir,"payload.tmp"),FileMode.CreateNew,FileAccess.ReadWrite,FileShare.None,65536,FileOptions.DeleteOnClose)){
                int length=reader.ReadInt32();
                if(length<=0 || length>64*1024*1024)throw new InvalidDataException();
                byte lc=reader.ReadByte();
                if(lc<4 || lc>8)throw new InvalidDataException();
                var expected=reader.ReadBytes(32);
                var decoder=new SevenZip.Compression.LZMA.Decoder();
                decoder.SetDecoderProperties(new byte[]{lc,0,0,0,1});
                decoder.Code(stream,temp,stream.Length-stream.Position,length,null);
                if(temp.Length!=length)throw new InvalidDataException();
                RestoreOffsets(temp,length);
                temp.Position=0;
                using(var hash=System.Security.Cryptography.SHA256.Create()){
                    if(!System.Linq.Enumerable.SequenceEqual(expected,hash.ComputeHash(temp)))
                        throw new InvalidDataException("データが破損しています。配布元から再取得してください。");
                }
                temp.Position=0;
                using(var zip=new ZipArchive(temp,ZipArchiveMode.Read,true)){
                foreach(var entry in zip.Entries){
                    string name=entry.FullName;
                    if(name.StartsWith(prefix,StringComparison.Ordinal))name=name.Substring(prefix.Length);
                    else if(name!="MovPlay.ps1")continue;
                    string path=Path.GetFullPath(Path.Combine(dir,name));
                    if(!path.StartsWith(dir+"\\",StringComparison.OrdinalIgnoreCase))throw new InvalidDataException();
                    Directory.CreateDirectory(Path.GetDirectoryName(path));
                    using(var output=new FileStream(path,FileMode.CreateNew,FileAccess.Write))
                    using(var input=entry.Open())input.CopyTo(output);
                }
            }
        }
    }
    static void ProcessPackage(bool verify,bool uninstall,bool? target=null,IProgress<string> progress=null) {
        string dir=Path.Combine(Path.GetTempPath(),"MovPlaySetup-"+Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(dir);
        try {
            bool x64=target??Environment.Is64BitOperatingSystem;
            Extract(dir,x64);
            foreach(string path in Directory.GetFiles(dir,"*",SearchOption.AllDirectories)){
                if(!path.EndsWith(".exe") && !path.EndsWith(".dll"))continue;
                using(var r=new BinaryReader(File.OpenRead(path))){
                    r.BaseStream.Position=60;
                    r.BaseStream.Position=r.ReadUInt32();
                    if(r.ReadUInt32()!=0x4550 || r.ReadUInt16()!=(x64?0x8664:0x14c))throw new InvalidDataException();
                }
            }
            foreach(string f in new[]{"MovPlay.exe","MovPlayThumb.dll","MovPlay.ps1",@"ffmpeg\ffmpeg.exe",@"ffmpeg\ffprobe.exe",@"ffmpeg\FFMPEG-LICENSE.txt"})
                if(new FileInfo(Path.Combine(dir,f)).Length==0)throw new InvalidDataException(f);
            var psi=new ProcessStartInfo(Path.Combine(Environment.SystemDirectory,@"WindowsPowerShell\v1.0\powershell.exe"),
                "-NoProfile -ExecutionPolicy Bypass -File \""+Path.Combine(dir,"MovPlay.ps1")+"\" "+(uninstall?"-Uninstall":"-Install -Answer "+(verify?"n":"y,n,n")));
            psi.WorkingDirectory=dir;
            psi.UseShellExecute=false;
            psi.CreateNoWindow=true;
            psi.RedirectStandardInput=psi.RedirectStandardOutput=psi.RedirectStandardError=true;
            if(progress!=null)progress.Report(uninstall?"登録を解除しています…":"インストールを準備しています…");
            using(var p=Process.Start(psi)){
                var stdout=new System.Text.StringBuilder();
                var stderr=p.StandardError.ReadToEndAsync();
                // Answers go in -Answer. Never feed them on stdin: the OS code page can mangle them.
                p.StandardInput.Close();
                string line;
                while((line=p.StandardOutput.ReadLine())!=null){
                    stdout.AppendLine(line);
                    if(progress==null)continue;
                    switch(line.Trim()){
                        case "MP:files":progress.Report("本体と FFmpeg を配置しています…");break;
                        case "MP:register":progress.Report("動画メニューとサムネイルを登録しています…");break;
                        case "MP:permission":progress.Report("PC 内配信のため、管理者の確認をお待ちしています。");break;
                        case "MP:compact":progress.Report("ファイルの圧縮を仕上げています…");break;
                        case "MP:check":progress.Report("インストール結果を確認しています…");break;
                    }
                }
                p.WaitForExit();
                if(p.ExitCode!=0)throw new Exception("セットアップを完了できませんでした。\r\n"+stderr.Result+"\r\n"+stdout);
                if(!verify && !uninstall){
                    if(stdout.ToString().IndexOf("MP:check",StringComparison.Ordinal)<0)
                        throw new Exception("インストールが最後まで進みませんでした。\r\n"+stdout);
                    string app=Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),"MovPlay");
                    foreach(string source in Directory.GetFiles(dir,"*",SearchOption.AllDirectories)){
                        string dest=Path.Combine(app,source.Substring(dir.Length+1));
                        if(!File.Exists(dest)||new FileInfo(dest).Length!=new FileInfo(source).Length)
                            throw new IOException("配置を確認できませんでした。\r\n"+dest);
                    }
                }
            }
        } finally {Directory.Delete(dir,true);}
    }
    [STAThread] static int Main(string[] args){
        if(args.Length==1 && args[0]=="--verify"){
            try{ProcessPackage(true,false);ProcessPackage(true,false,!Environment.Is64BitOperatingSystem);return 0;}
            catch{return 1;}
        }
        Application.EnableVisualStyles();
        Application.Run(new Setup());
        return 0;
    }
}
