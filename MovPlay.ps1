# MovPlay のセットアップ - Windows 純正メディア プレーヤーで ProRes などを再生し、エクスプローラーのサムネイルも整える
# ソフトを別途インストールせずに動く（必要な ffmpeg は同梱）。再生そのものは MovPlay.exe（窓なし）が行う。
#   -Install    : 確認のうえ、「開く」の引き継ぎ・右クリックメニュー・「プログラムから開く」・サムネイル・スタート メニューを登録
#   -Uninstall  : 登録とファイルを削除し、メディア プレーヤーの「開く」を元に戻す
param(
    [switch]$Install,
    [switch]$Uninstall,
    # セットアップ EXE から返事を順に渡す（例: y,n,n）。標準入力は文字コードで化けることがあるため使わない
    [string]$Answer
)

$ErrorActionPreference = 'Stop'

# ===== 設定 =====
$AppName    = 'MovPlay'
$AppDir     = Join-Path $env:LOCALAPPDATA $AppName
$PlayerName = 'メディア プレーヤー'              # 「プログラムから開く」や既定のアプリでの名前（純正と同じ）
$MenuText   = 'メディア プレーヤーで再生'
$ClearLink  = Join-Path ([Environment]::GetFolderPath('Programs')) 'MovPlay のキャッシュを削除.lnk'
# 右クリックメニューを出す拡張子
$Exts       = @('.mov', '.mxf', '.mkv', '.webm', '.avi', '.flv', '.m2ts', '.mts', '.ts', '.mpg', '.mpeg', '.vob', '.ogv', '.3gp', '.m4v', '.wmv', '.dv', '.gif')
# サムネイルを付ける拡張子（GIF は Windows 標準の表示のほうがよいので除く）
$ThumbExts  = @($Exts | Where-Object { $_ -ne '.gif' })
$PlayerFamily = 'Microsoft.ZuneMusic_8wekyb3d8bbwe'

# MovPlay.exe と MovPlayThumb.dll が読む設定（HKCU\Software\MovPlay に書き込む）
$Tuning = [ordered]@{
    # 透過部分の表示（再生時のチェック柄）
    CheckDark1   = 0x2D2C2F   # 通常（暗いチェック）
    CheckDark2   = 0x3A393D
    CheckLight1  = 0xFFFFFF   # 素材が暗いとき（白とグレーのチェック）
    CheckLight2  = 0xB9B9B9
    BgDark       = 0x2D2C2F   # 「背景に近い色」の判定に使う基準色
    NearDist     = 48         # この RGB 距離未満を背景色に近いとみなす
    DarkLuma     = 40         # これより暗い色（黒など）も背景に同化するとみなす
    NearRatioPct = 25         # 不透明部分のうち近い色がこの割合（%）以上なら明るいチェック
    CheckRows    = 24         # 縦に並ぶマスの数（1080p なら 1 マス 45px）
    # 半透明の影を不透明に見せない補正（再生・サムネイル共通）
    #   半透明部分の多くが暗い色（影・墨など）の素材だけ「不透明度 ^ 4」で薄く見せる。例: 85% → 約 52%
    #   明るい半透明（光・粒・紙吹雪など）は元の不透明度のまま（薄くすると見えなくなるため）
    ShadowPower10  = 40       # 補正の強さ ×10
    ShadowLuma     = 80       # この明るさ未満の半透明部分を「影」とみなす
    ShadowRatioPct = 50       # 半透明部分のうち影がこの割合（%）以上なら補正する
    OffsetPct      = 50       # サムネイルに使うコマの位置（動画の何 % の所か）
}

# ===== 共通 =====
$ThumbKey   = '{e357fccd-a995-4576-b01f-234630154e96}'  # Windows のサムネイル提供元の登録名
$ThumbClsid = '{6B1F3D2A-8C4E-4F7A-9B51-2D7E0C9A4F13}'  # MovPlayThumb.dll

function Set-Value([string]$key, [string]$name, $value, [string]$type = 'String') {
    if (!$key.StartsWith('HKCU:\')) { throw "対象外のキー $key" }
    $sub = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey($key.Substring(6))
    try {
        if ($name -eq '(default)') { $name = '' }
        $sub.SetValue($name,$value,[Microsoft.Win32.RegistryValueKind]$type)
    } finally { $sub.Dispose() }
}
# 拡張子をダブルクリックしたときに使われる関連付け（ProgID）。何も決まっていなければ 'Unknown'
function Get-OpenApp([string]$ext) {
    if (-not ('MovPlayAssoc' -as [type])) {
        Add-Type -Namespace '' -Name MovPlayAssoc -MemberDefinition '[DllImport("shlwapi.dll", CharSet = CharSet.Unicode)] public static extern int AssocQueryStringW(int f, int s, string a, string v, System.Text.StringBuilder o, ref int n);'
    }
    $sb = New-Object System.Text.StringBuilder 512; $n = 512
    if ([MovPlayAssoc]::AssocQueryStringW(0, 20, $ext, $null, $sb, [ref]$n) -eq 0) { $sb.ToString() } else { 'Unknown' }
}
$script:Answers = $null
if ($Answer) { $script:Answers = New-Object 'Collections.Generic.Queue[string]'; foreach ($a in $Answer -split ',') { $script:Answers.Enqueue($a) } }
function Read-Yes([string]$prompt) {
    # 返事が渡されていれば順に使う（足りない分は「いいえ」）。なければ画面で聞く
    $reply = if ($null -ne $script:Answers) { if ($script:Answers.Count -gt 0) { $script:Answers.Dequeue() } else { 'n' } } else { Read-Host $prompt }
    $reply -match '^\s*(y|yes|はい|ｙ)\s*$'
}

# 使用中で今は消せないファイルを、次のログイン時に消す予約をする（管理者権限なしでできる HKCU の RunOnce）
function Remove-Later([string]$path) {
    $name = 'MovPlayCleanup_' + [guid]::NewGuid().ToString('N').Substring(0, 8)
    $cmd = if (Test-Path -LiteralPath $path -PathType Container) { "cmd.exe /c rmdir /s /q `"$path`"" } else { "cmd.exe /c del /f /q `"$path`"" }
    Set-Value 'HKCU:\Software\Microsoft\Windows\CurrentVersion\RunOnce' $name $cmd
}

# 使用中でも差し替えられるようにコピーする（使用中の古いファイルは名前を変えて退避し、あとで消す）
function Copy-Replace([string]$src, [string]$dst) {
    if (Test-Path -LiteralPath $dst) {
        try { Remove-Item -LiteralPath $dst -Force }
        catch {
            $old = "$dst.old{0}" -f (Get-Date).Ticks
            Rename-Item -LiteralPath $dst -NewName (Split-Path $old -Leaf)
            Remove-Later $old
        }
    }
    Copy-Item -LiteralPath $src -Destination $dst -Force
}

# メディア プレーヤーが、この PC の中の配信（MovPlay の流し込み）を受け取れるか
function Test-Loopback {
    [bool](& CheckNetIsolation.exe LoopbackExempt -s 2>$null | Select-String -SimpleMatch $PlayerFamily.ToLower())
}
# 受け取りの許可を出す／外す（Windows の決まりで管理者の確認が 1 回出る）
function Set-Loopback([bool]$on) {
    $arg = "LoopbackExempt -$(if ($on) { 'a' } else { 'd' }) -n=$PlayerFamily"
    try { Start-Process CheckNetIsolation.exe -ArgumentList $arg -Verb RunAs -Wait -WindowStyle Hidden } catch { }
}

# ===== インストール =====
# メディア プレーヤーの画像（この PC に入っているもの）から .ico を作る。PNG をそのまま詰める形式
function New-IconFromPlayer([string]$baseName, [string]$dst) {
    $pkg = $playerPackage
    if (-not $pkg) { return $false }
    $pngs = @(foreach ($size in 16, 20, 24, 32, 40, 48, 64, 256) {
        $f = Join-Path $pkg.InstallLocation "Assets\$baseName.targetsize-$size.png"
        if (Test-Path -LiteralPath $f) { [pscustomobject]@{ Size = $size; Bytes = [IO.File]::ReadAllBytes($f) } }
    })
    if (-not $pngs.Count) { return $false }
    $ms = New-Object IO.MemoryStream
    $w = New-Object IO.BinaryWriter $ms
    $w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$pngs.Count)
    $offset = 6 + 16 * $pngs.Count
    foreach ($p in $pngs) {
        $d = [byte]($p.Size % 256)   # 256 は 0 と書く決まり
        $w.Write($d); $w.Write($d); $w.Write([byte]0); $w.Write([byte]0)
        $w.Write([uint16]1); $w.Write([uint16]32); $w.Write([uint32]$p.Bytes.Length); $w.Write([uint32]$offset)
        $offset += $p.Bytes.Length
    }
    foreach ($p in $pngs) { $w.Write($p.Bytes) }
    $w.Flush()
    [IO.File]::WriteAllBytes($dst, $ms.ToArray())
    return $true
}
function Confirm-Install {
    Write-Host "MovPlay と FFmpeg を $AppDir に保存します。"
    Write-Host '純正の「開く」、動画メニュー、サムネイルを登録します。'
    Write-Host 'PC 内配信で管理者の確認が出る場合があります。拒否時は MP4 に変換後、再生します。'
    return Read-Yes 'インストールしますか？ (Y = はい / N = いいえ)'
}

# Windows が覚えているサムネイル（古い表示）を消す。エクスプローラーを一度閉じて開き直す
function Reset-ThumbCache {
    $dir = Join-Path $env:LOCALAPPDATA 'Microsoft\Windows\Explorer'
    Write-Host 'エクスプローラーを一度閉じて、サムネイルの記憶を消します...'
    for ($n = 0; $n -lt 10; $n++) {
        Get-Process -Name explorer -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
        Start-Sleep -Milliseconds 700
        Get-ChildItem -LiteralPath $dir -Filter 'thumbcache_*.db' -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
        if (-not (Get-ChildItem -LiteralPath $dir -Filter 'thumbcache_*.db' -ErrorAction SilentlyContinue | Where-Object Length -gt 1MB)) { break }
    }
    if (-not (Get-Process -Name explorer -ErrorAction SilentlyContinue)) { Start-Process explorer.exe }
    Write-Host 'サムネイルの記憶を消しました。' -ForegroundColor Green
}

function Do-Install {
    if (-not (Confirm-Install)) {
        Write-Host "`nインストールを中止しました。何も変更していません。" -ForegroundColor Yellow
        return
    }

    Write-Output 'MP:files'
    # 前のアンインストールが予約した「フォルダーごと削除」が残っていると、次のログインで入れたばかりの本体が消える。ここで外す
    # （使用中で消せなかった古いファイル .old の削除予約は残す）
    $runOnce = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey('Software\Microsoft\Windows\CurrentVersion\RunOnce', $true)
    if ($runOnce) {
        try {
            foreach ($n in $runOnce.GetValueNames()) {
                if ($n -like 'MovPlayCleanup_*' -and [string]$runOnce.GetValue($n) -eq "cmd.exe /c rmdir /s /q `"$AppDir`"") { $runOnce.DeleteValue($n) }
            }
        } finally { $runOnce.Dispose() }
    }
    $srcFfmpeg = Join-Path $PSScriptRoot 'ffmpeg'
    if (-not (Test-Path -LiteralPath (Join-Path $srcFfmpeg 'ffmpeg.exe'))) { throw '同梱の ffmpeg フォルダーが見つかりません。zip を展開したフォルダーから install.bat を実行してください。' }
    $exeSrc = Join-Path $PSScriptRoot 'MovPlay.exe'
    if (-not (Test-Path -LiteralPath $exeSrc)) { throw 'MovPlay.exe が見つかりません。zip を展開したフォルダーから install.bat を実行してください。' }
    $dllSrc = Join-Path $PSScriptRoot 'MovPlayThumb.dll'

    # 本体・ffmpeg・サムネイル拡張をコピー（アンインストール用にこのスクリプトも）
    New-Item -ItemType Directory -Force -Path (Join-Path $AppDir 'ffmpeg') | Out-Null
    $script = Join-Path $AppDir 'MovPlay.ps1'
    if ($PSCommandPath -ne $script) { Copy-Item -LiteralPath $PSCommandPath -Destination $script -Force }
    $exe = Join-Path $AppDir 'MovPlay.exe'
    Copy-Replace $exeSrc $exe
    Get-ChildItem -LiteralPath $srcFfmpeg -File | ForEach-Object { Copy-Replace $_.FullName (Join-Path $AppDir "ffmpeg\$($_.Name)") }
    $dll = Join-Path $AppDir 'MovPlayThumb.dll'
    if (Test-Path -LiteralPath $dllSrc) { Copy-Replace $dllSrc $dll }

    # Only compress media tools while registering the player. Never lock MovPlay.exe during launch.
    $compact = $null
    try {
        $mediaPaths = @(Get-ChildItem -LiteralPath $srcFfmpeg -File | ForEach-Object { '"' + (Join-Path $AppDir "ffmpeg\$($_.Name)") + '"' })
        $compact = Start-Process -FilePath "$env:SystemRoot\System32\compact.exe" -ArgumentList ("/c /exe:LZX /i /q " + ($mediaPaths -join ' ')) -WindowStyle Hidden -PassThru
    } catch { Write-Verbose $_ }
    Write-Output 'MP:register'
    $playerPackage = Get-AppxPackage -Name Microsoft.ZuneMusic -ErrorAction SilentlyContinue | Select-Object -First 1

    # アイコン: メディア プレーヤーと同じ見た目にする（アプリ用と動画ファイル用）
    $appIco = Join-Path $AppDir 'player.ico'; $fileIco = Join-Path $AppDir 'video.ico'
    if (-not (New-IconFromPlayer 'MediaPlayerAppList' $appIco)) { $appIco = $null }
    if (-not (New-IconFromPlayer 'MediaPlayerFileExtension' $fileIco)) { $fileIco = $null }

    # MovPlay.exe は窓を出さない。拡張子ごとに登録して、種類の表示（MOV ファイル など）は今のままにする
    $cmd = "`"$exe`" `"%1`""
    Remove-Item -Path "HKCU:\Software\Classes\$AppName.Video" -Recurse -Force -ErrorAction SilentlyContinue   # 古い版の登録
    $cap = 'HKCU:\Software\MovPlay\Capabilities'
    Set-Value $cap 'ApplicationName' $PlayerName
    Set-Value $cap 'ApplicationDescription' 'ProRes や透過動画もそのまま再生できます'
    if ($appIco) { Set-Value $cap 'ApplicationIcon' "$appIco,0" }
    foreach ($ext in $Exts) {
        $prog = "HKCU:\Software\Classes\$AppName$ext"
        Set-Value $prog '(default)' "$($ext.TrimStart('.').ToUpper()) ファイル"
        Set-Value "$prog\shell\open" 'FriendlyAppName' $PlayerName
        Set-Value "$prog\shell\open" 'MultiSelectModel' 'Player'   # 何本選んでも全部開ける（純正と同じ）
        Set-Value "$prog\shell\open\command" '(default)' $cmd
        Set-Value "$prog\Application" 'ApplicationName' $PlayerName
        if ($appIco) { Set-Value "$prog\Application" 'ApplicationIcon' "$appIco,0"; Set-Value "$prog\shell\open" 'Icon' $appIco }
        # 動画はメディア プレーヤーの動画アイコン、GIF は写真なので Windows の画像アイコン
        $icon = if ($ext -eq '.gif') { '%SystemRoot%\System32\imageres.dll,-71' } else { $fileIco }
        if ($icon) { Set-Value "$prog\DefaultIcon" '(default)' $icon 'ExpandString' }
        Set-Value "HKCU:\Software\Classes\$ext\OpenWithProgids" "$AppName$ext" ''
        Remove-ItemProperty -Path "HKCU:\Software\Classes\$ext\OpenWithProgids" -Name "$AppName.Video" -ErrorAction SilentlyContinue
        Set-Value "$cap\FileAssociations" $ext "$AppName$ext"
        # 開くアプリが何も決まっていない動画（.mxf など）だけ、ダブルクリックで MovPlay が開くようにする（決まっている物は変えない）
        if ($ext -ne '.gif' -and (Get-OpenApp $ext) -eq 'Unknown') { Set-Value "HKCU:\Software\Classes\$ext" '(default)' "$AppName$ext" }

        $menu = "HKCU:\Software\Classes\SystemFileAssociations\$ext\shell\$AppName"
        Set-Value $menu 'MUIVerb' $MenuText
        Set-Value $menu 'MultiSelectModel' 'Player'
        if ($appIco) { Set-Value $menu 'Icon' $appIco }
        Set-Value "$menu\command" '(default)' $cmd
    }
    Set-Value 'HKCU:\Software\RegisteredApplications' $AppName 'Software\MovPlay\Capabilities'
    # サムネイル（DLL が同梱の ffmpeg でコマを取り出し、透過は本物の透過で返す）
    if (Test-Path -LiteralPath $dll) {
        $clsKey = "HKCU:\Software\Classes\CLSID\$ThumbClsid"
        # 古い版の値が残らないよう、MovPlay 自身の登録だけをいったん消してから作り直す
        Remove-Item -Path $clsKey -Recurse -Force -ErrorAction SilentlyContinue
        Set-Value $clsKey '(default)' 'MovPlay Thumbnail'
        # Icaros と同じく、Windows の補助プロセス（隔離）で動かす。データの流れを直接読むのでパスは要らない。壊れた動画でもエクスプローラーは落ちない
        Set-Value "$clsKey\InprocServer32" '(default)' $dll
        Set-Value "$clsKey\InprocServer32" 'ThreadingModel' 'Apartment'
        foreach ($ext in $ThumbExts) {
            $key = "HKCU:\Software\Classes\$ext\ShellEx\$ThumbKey"
            $prev = (Get-ItemProperty $key -ErrorAction SilentlyContinue).'(default)'
            if ($prev -ne $ThumbClsid) {
                Set-Value 'HKCU:\Software\MovPlay\PreviousThumbnails' $ext ([string]$prev)
            }
            Set-Value $key '(default)' $ThumbClsid
        }
    }

    # MovPlay.exe と DLL が読む設定
    $k = 'HKCU:\Software\MovPlay'
    $ffmpeg = Join-Path $AppDir 'ffmpeg\ffmpeg.exe'; $ffprobe = Join-Path $AppDir 'ffmpeg\ffprobe.exe'
    Set-Value $k 'FFmpeg' $ffmpeg
    Set-Value $k 'FFprobe' $ffprobe
    foreach ($name in $Tuning.Keys) { Set-Value $k $name $Tuning[$name] DWord }
    Remove-ItemProperty -Path $k -Name 'ThumbAlphaPower10', 'AlphaPower10' -ErrorAction SilentlyContinue   # 古い版の設定
    Set-Value $k 'Exe' $exe

    # 純正メディア プレーヤーの「開く」を MovPlay.exe 経由にする（元の値は保存して、アンインストールで戻す）
    # メディア プレーヤーの更新で戻っても、次に MovPlay が動いたとき（再生・サムネイル表示）に自動で直る
    Set-Value $k 'RedirectOpen' 1 DWord
    $redirect = Start-Process -FilePath $exe -ArgumentList '--redirect-on' -WindowStyle Hidden -PassThru
    $redirect.WaitForExit()
    if ($redirect.ExitCode -ne 0) { throw '「開く」の登録に失敗しました。' }

    # 変換しながら流し込むための許可（メディア プレーヤーが PC 内の配信を受け取れるようにする）
    $alreadyAllowed = Test-Loopback
    if (-not $alreadyAllowed) {
        Write-Output 'MP:permission'
        Write-Host "`n「管理者の確認」が出たら「はい」を押してください（流し込み再生の許可です）。" -ForegroundColor Cyan
        Set-Loopback $true
    }
    $stream = $alreadyAllowed -or (Test-Loopback)
    if ($stream -and !$alreadyAllowed) { Set-Value $k 'AddedLoopback' 1 DWord }
    Set-Value $k 'Stream' ([int]$stream) DWord
    if (-not $stream) { Write-Host '許可が出なかったので、変換が終わってから開く方式で動きます（2 日を過ぎた分は次回の予備変換時に削除します）。' -ForegroundColor Yellow }

    # スタート メニューに「キャッシュを削除」（流し込みが使えないときの予備の変換用）
    $lnk = (New-Object -ComObject WScript.Shell).CreateShortcut($ClearLink)
    $lnk.TargetPath = $exe
    $lnk.Arguments = '--clear-cache'
    $lnk.Description = 'MovPlay が変換した動画（キャッシュ）を削除します'
    $lnk.IconLocation = if ($appIco) { "$appIco,0" } else { 'shell32.dll,31' }
    $lnk.Save()

    # Only the installed application files. A failed compression never blocks playback.
    try {
        Write-Output 'MP:compact'
        $targets = @($exe,$dll,$script,$appIco,$fileIco)
        if ($compact) { $compact.WaitForExit(); $compact.Dispose() }
        else { $targets += @(Get-ChildItem -LiteralPath $srcFfmpeg -File | ForEach-Object { Join-Path $AppDir "ffmpeg\$($_.Name)" }) }
        $targets = @($targets | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) })
        & "$env:SystemRoot\System32\compact.exe" /c /exe:LZX /i /q @targets | Out-Null
    } catch { Write-Verbose $_ }

    Write-Output 'MP:check'
    # アイコンの変更をエクスプローラーにすぐ反映させる
    if (-not ('MovPlayShell' -as [type])) {
        Add-Type -Namespace '' -Name MovPlayShell -MemberDefinition '[DllImport("shell32.dll")] public static extern void SHChangeNotify(int e, uint f, IntPtr a, IntPtr b);'
    }
    [MovPlayShell]::SHChangeNotify(0x08000000, 0, [IntPtr]::Zero, [IntPtr]::Zero)

    # 再起動後も動くか: 必要なものがすべて残る場所（ユーザーのレジストリと %LOCALAPPDATA%）にあるか確かめる
    $problems = @()
    if (-not (Test-Path -LiteralPath $exe)) { $problems += 'MovPlay.exe のコピー' }
    if (-not (Test-Path -LiteralPath $ffmpeg) -or -not (Test-Path -LiteralPath $ffprobe)) { $problems += 'ffmpeg' }
    $menuCmd = (Get-ItemProperty "HKCU:\Software\Classes\SystemFileAssociations\.mov\shell\$AppName\command" -ErrorAction SilentlyContinue).'(default)'
    if ($menuCmd -notlike "*$exe*") { $problems += '右クリックメニュー' }
    $progCmd = (Get-ItemProperty "HKCU:\Software\Classes\$AppName.mov\shell\open\command" -ErrorAction SilentlyContinue).'(default)'
    if ($progCmd -notlike "*$exe*") { $problems += '「プログラムから開く」' }
    $dllReg = (Get-ItemProperty "HKCU:\Software\Classes\CLSID\$ThumbClsid\InprocServer32" -ErrorAction SilentlyContinue).'(default)'
    if (-not $dllReg -or -not (Test-Path -LiteralPath $dllReg)) { $problems += 'サムネイル' }
    if ($problems.Count) { throw "登録を確認できませんでした: $($problems -join ', ')" }

    Write-Host '完了しました。動画の右クリックから再生できます。'
    if (Read-Yes '既定のアプリ設定を開きますか？ (Y/N)') { Start-Process "ms-settings:defaultapps?registeredAppUser=$AppName" }
    if (Read-Yes '縮小表示をリセットしますか？ エクスプローラーが閉じます。コピー中は N を選んでください。(Y/N)') { Reset-ThumbCache }
    Write-Host 'サムネイルの反映には PC を再起動してください。' -ForegroundColor Yellow
}

function Do-Uninstall {
    $addedLoopback = (Get-ItemProperty HKCU:\Software\MovPlay -ErrorAction SilentlyContinue).AddedLoopback
    Write-Host '=== MovPlay アンインストール ===' -ForegroundColor Cyan
    # メディア プレーヤーの「開く」を元に戻し、流し込み中なら止める
    $exe = Join-Path $AppDir 'MovPlay.exe'
    if (Test-Path -LiteralPath $exe) { Start-Process -FilePath $exe -ArgumentList '--redirect-off' -Wait }
    try { [void][Threading.EventWaitHandle]::OpenExisting('Local\MovPlay.Stream.Quit').Set(); Start-Sleep -Milliseconds 500 } catch { }
    foreach ($ext in $Exts) {
        Remove-Item -Path "HKCU:\Software\Classes\SystemFileAssociations\$ext\shell\$AppName", "HKCU:\Software\Classes\$AppName$ext" -Recurse -Force -ErrorAction SilentlyContinue
        Remove-ItemProperty -Path "HKCU:\Software\Classes\$ext\OpenWithProgids" -Name "$AppName.Video", "$AppName$ext" -ErrorAction SilentlyContinue
        if ((Get-ItemProperty "HKCU:\Software\Classes\$ext" -ErrorAction SilentlyContinue).'(default)' -eq "$AppName$ext") { Remove-ItemProperty -Path "HKCU:\Software\Classes\$ext" -Name '(default)' -ErrorAction SilentlyContinue }
        $k = "HKCU:\Software\Classes\$ext\ShellEx\$ThumbKey"
        if ((Get-ItemProperty $k -ErrorAction SilentlyContinue).'(default)' -eq $ThumbClsid) {
            $prev = (Get-ItemProperty 'HKCU:\Software\MovPlay\PreviousThumbnails' -ErrorAction SilentlyContinue).$ext
            if ($prev) { Set-Value $k '(default)' $prev }
            else { Remove-ItemProperty $k -Name '(default)' -ErrorAction SilentlyContinue }
        }
    }
    Remove-Item -Path "HKCU:\Software\Classes\CLSID\$ThumbClsid", "HKCU:\Software\Classes\$AppName.Video", 'HKCU:\Software\MovPlay' -Recurse -Force -ErrorAction SilentlyContinue
    Remove-ItemProperty -Path 'HKCU:\Software\RegisteredApplications' -Name $AppName -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $ClearLink -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $AppDir -Recurse -Force -ErrorAction SilentlyContinue
    if ($addedLoopback -eq 1 -and (Test-Loopback)) {
        Write-Host '「管理者の確認」が出たら「はい」を押してください（流し込み再生の許可を外します）。' -ForegroundColor Cyan
        Set-Loopback $false
    }
    if (Test-Path -LiteralPath $AppDir) {
        Remove-Later $AppDir
        Write-Host 'エクスプローラーが使用中のファイルは、次にログインしたとき自動的に消えます。' -ForegroundColor DarkGray
    }
    Write-Host '削除しました。' -ForegroundColor Green
}

try {
    if ($Install)       { Do-Install }
    elseif ($Uninstall) { Do-Uninstall }
    else { Write-Host '使い方: -Install / -Uninstall（ふだんは install.bat / uninstall.bat を使ってください）' }
} catch {
    Write-Host "`nエラー: $($_.Exception.Message)" -ForegroundColor Red
    Read-Host 'Enter で閉じます' | Out-Null
    exit 1
}
