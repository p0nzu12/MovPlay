param([string]$X86Root="$env:USERPROFILE\movplay-build\build32-1")
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot
Add-Type -AssemblyName System.IO.Compression.FileSystem
$payload=Join-Path $env:TEMP ("MovPlay-"+[guid]::NewGuid().ToString('N')+".lzma")
$dist=Join-Path $root 'dist'
New-Item -ItemType Directory -Force -Path $dist | Out-Null
function Check-Binaries($BinRoot,$Arch){
$machine=if($Arch -eq 'x86'){0x14c}else{0x8664}
$media=Join-Path $BinRoot 'ffmpeg'
foreach($name in 'libvpx-1.dll','VPX-LICENSE.txt'){
    if(!(Get-Item -LiteralPath (Join-Path $media $name)).Length){throw "Missing $name"}
}
foreach($name in 'ffmpeg.exe','ffprobe.exe','avcodec-62.dll','avfilter-11.dll','avformat-62.dll','avutil-60.dll','swresample-6.dll','swscale-9.dll','FFMPEG-LICENSE.txt'){
    if(!(Get-Item -LiteralPath (Join-Path $media $name)).Length){throw "Missing $name"}
}
$bins=@("$BinRoot\MovPlay.exe","$BinRoot\MovPlayThumb.dll")
$bins+=Get-ChildItem -LiteralPath $media -File | Where-Object Extension -in '.dll','.exe' | ForEach-Object FullName
foreach($bin in $bins){
    $r=[IO.BinaryReader]::new([IO.File]::OpenRead($bin))
    try {
        $r.BaseStream.Position=60
        $r.BaseStream.Position=$r.ReadUInt32()
        if($r.ReadUInt32() -ne 0x4550 -or $r.ReadUInt16() -ne $machine){throw "Expected $Arch binary: $bin"}
    } finally {$r.Dispose()}
}
}
Check-Binaries $root x64
Check-Binaries $X86Root x86
$flags="/platform:anycpu"
$final=Join-Path $dist "MovPlaySetup.exe"
$exe=Join-Path $env:TEMP ("MovPlaySetup-"+[guid]::NewGuid().ToString("N")+".exe")
try {
    # Keep the original source. Strip only full-line PowerShell comments in the package.
    $script=Get-Content -LiteralPath "$root\MovPlay.ps1" -Encoding UTF8 -Raw
    $tok=$null; $errors=$null
    [void][Management.Automation.Language.Parser]::ParseInput($script,[ref]$tok,[ref]$errors)
    if($errors){throw 'Source parse failed'}
    $builder=New-Object Text.StringBuilder($script)
    for($i=$tok.Count-1;$i -ge 0;$i--){
        $t=$tok[$i]
        if($t.Kind -eq 'Comment' -and $t.Text -match '^#(?!requires\b)' -and $t.Extent.StartScriptPosition.Line.TrimStart().StartsWith('#')){
            [void]$builder.Remove($t.Extent.StartOffset,$t.Text.Length)
        }
    }
    $small=$builder.ToString()
    $checkTokens=$null
    [void][Management.Automation.Language.Parser]::ParseInput($small,[ref]$checkTokens,[ref]$errors)
    $before=@($tok | Where-Object Kind -ne Comment)
    if($errors -or $before.Count -ne @($checkTokens | Where-Object Kind -ne Comment).Count){throw 'Token count mismatch'}
    $checkTokens=@($checkTokens | Where-Object Kind -ne Comment)
    for($i=0;$i -lt $before.Count;$i++){
        if($before[$i].Kind -ne $checkTokens[$i].Kind -or $before[$i].Text -cne $checkTokens[$i].Text){throw 'Token mismatch'}
    }
    [IO.File]::WriteAllText("$payload.ps1",$small,[Text.UTF8Encoding]::new($true))
    & python "$PSScriptRoot\compress.py" $payload "$payload.ps1" "$root" "$X86Root"
    if($LASTEXITCODE){throw 'Compression failed'}
    $decoder=@(Get-ChildItem "$PSScriptRoot\lzma" -Recurse -Filter *.cs -File | ForEach-Object FullName)
    & "$env:windir\Microsoft.NET\Framework64\v4.0.30319\csc.exe" /nologo /target:winexe $flags /optimize+ /reference:System.IO.Compression.dll /reference:System.Windows.Forms.dll /reference:System.Drawing.dll "/resource:$payload,package" "/out:$exe" "$PSScriptRoot\Setup.cs" @decoder
    if($LASTEXITCODE){throw 'Compilation failed'}
    $check=Start-Process -FilePath $exe -ArgumentList '--verify' -WindowStyle Hidden -Wait -PassThru
    if($check.ExitCode -ne 0){throw 'Verification failed'}
    Copy-Item -LiteralPath $exe -Destination $final -Force
    Get-Item $final | Select-Object Name,Length
} finally {if(Test-Path -LiteralPath "$payload.ps1"){Remove-Item -LiteralPath "$payload.ps1"};if(Test-Path -LiteralPath $exe){Remove-Item -LiteralPath $exe};if(Test-Path -LiteralPath $payload){Remove-Item -LiteralPath $payload}}
