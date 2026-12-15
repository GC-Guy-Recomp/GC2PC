<#
gc2pc DLSS Setup (T99z90 gc2pc_dlsssetup).

One click (Universal settings > "DLSS Setup...", or "DLSS Setup.bat") makes gc2pc's DLSS pack (gc2pc\dlss_pack\) without
any manual file copying, then puts it into every converted game:
  1. checks the graphics card (NVIDIA RTX needed for DLSS; RTX 50 for NVIDIA's own neural-rendering file);
  2. ReShade: gc2pc's own build of ReShade 6.8.0 (gc2pc\dlss_setup\ReShade64.dll; source\reshade_fork\Build-ReShade.ps1
     builds it from crosire's source when it is missing);
  3. downloads, at pinned versions, each from its author's own page, and checks every file's SHA-256:
       nvngx_dlss.dll 310.9.16 (DLSS anti-aliasing / upscaling)  NVIDIA's GitHub (github.com/NVIDIA/DLSS), NVIDIA signature checked
       DLSS5-Feeder 0.15.1 (dlss5-feed.addon64, DLSS5_Feed.fx)  github.com/jlrouzies-fr/DLSS5-Feeder releases (MIT)
       LumeniteFX Kernel motion vectors (commit f8cbbb4)          github.com/umar-afzaal/LumeniteFX (its licence allows only official links)
       ReShade.fxh / ReShadeUI.fxh                                github.com/crosire/reshade-shaders
  4. neural rendering (optional): needs two files gc2pc does not include or download, renodx-dlss5.addon64 and
     nvngx_dlssnr.dll.  The setup uses them only when you have them: from the DLSS folder next to gc2pc, the old DLSS
     pack, convert.ini dlss_source, a file you pick, or (nvngx_dlssnr.dll only) a copy signed by NVIDIA in one of your
     installed games.  It asks before it copies any of them.  Without them, everything but neural rendering works.
Settings files of the games (ReShade.ini, ReShadePreset.ini, dlss5-feed.cfg) are kept.  Log: gc2pc\dlss_setup.log.
GC2PC_NO_DLSSSETUP=1: the setup does nothing (the old way, convert.ini dlss_source / ..\DLSS, still works).
#>
param([switch]$Yes, [switch]$NoNeural, [string]$NeuralFile = "", [string]$RenoFile = "", [switch]$NoGames)
$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
try { [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12 } catch {}
$root = $PSScriptRoot
$setupDir = Join-Path $root "dlss_setup"; $cache = Join-Path $setupDir "cache"
$pack = Join-Path $root "dlss_pack"; $newPack = Join-Path $root "dlss_pack.new"; $oldPack = Join-Path $root "dlss_pack.old"
$log = Join-Path $root "dlss_setup.log"
try { Start-Transcript -Path $log -Force | Out-Null } catch {}

# ---------------------------------------------------------------------------------------------- pinned downloads
$PIN = @{
  DlssUrl     = "https://raw.githubusercontent.com/NVIDIA/DLSS/9981c6350dc58c0ce21f024fd65e31e851c31689/lib/Windows_x86_64/rel/nvngx_dlss.dll"
  DlssSha     = "D00B5B0AB29C3CA101B70C3A5ECB3A01B7EF33766A3383A28A18623083E6123E"
  DlssLicUrl  = "https://raw.githubusercontent.com/NVIDIA/DLSS/9981c6350dc58c0ce21f024fd65e31e851c31689/LICENSE.txt"
  DlssLicSha  = "D4216E39EBEF5F9B50A6712EBB37BEEB5379862A67733A9999C651F21592AAF0"
  FeedUrl     = "https://github.com/jlrouzies-fr/DLSS5-Feeder/releases/download/v0.15.1/DLSS5-Feeder-0.15.1.zip"
  FeedSha     = "2E44E81E691E75E532B9B7BABC278A12615CB7F0FD9EF854DA50E6EF17B272F4"
  FeedLicUrl  = "https://raw.githubusercontent.com/jlrouzies-fr/DLSS5-Feeder/3f624855276c4bde55145c712782477639b30e85/LICENSE"
  FeedLicSha  = "6562D5A5E3D7534711E34F4B34335F23F067ACC839AE5274C1250BF5F4654B8B"
  LumUrl      = "https://codeload.github.com/umar-afzaal/LumeniteFX/zip/f8cbbb4eccfcb7adf0d74bb358ba349272e3c1e9"
  RsHeadUrl   = "https://raw.githubusercontent.com/crosire/reshade-shaders/ee30868391d4ad103db60489820102d8fd40e3c1/Shaders/"
}
# file in the pack -> SHA-256 (all pinned files; the optional neural-rendering files are not in this list)
$FEED_FILES = [ordered]@{
  "dlss5-feed.addon64"                    = "3AFC8EFB5F516E94A2A068B2E90EAED360D1E30CA2C29B623E0CFADC1F05D50D"
  "reshade-shaders\Shaders\DLSS5_Feed.fx" = "CDAC08A721B14B97187DD86C5B5BEAD157C9063D7EE859A0F131A8EE791695F1"
}
$LUM_FILES = [ordered]@{   # path in the LumeniteFX zip -> path in the pack, SHA-256
  "Shaders/lumenite_Kernel.fx"                  = @("reshade-shaders\Shaders\lumenite_Kernel.fx", "DC44D101C568A8492606884037C86059A31B844FD5E144E733FB70DABC91F25C")
  "Shaders/include/lumenite_ColorManagement.fxh" = @("reshade-shaders\Shaders\include\lumenite_ColorManagement.fxh", "116D3C41CD48F7787A2ED87EEFC65FB2D9083FC1AB609766A3FBCCA3E62649A6")
  "Shaders/include/lumenite_Compute.fxh"         = @("reshade-shaders\Shaders\include\lumenite_Compute.fxh", "736E3F39FC0C48A405C4D10B0D158502009DB940E2673FF778E6B919D3C1A55F")
  "Shaders/include/lumenite_Helpers.fxh"         = @("reshade-shaders\Shaders\include\lumenite_Helpers.fxh", "8826D613944BE27E14095982B20098FFF6D45E91C7D4028473C2F5B784C80028")
  "Shaders/include/lumenite_Projections.fxh"     = @("reshade-shaders\Shaders\include\lumenite_Projections.fxh", "709EC414649B74E573CA0F12A5EF25998D332238F7CAB14A3D91053C8D388CAB")
  "Textures/lumenite_bluenoise256.png"           = @("reshade-shaders\Textures\lumenite_bluenoise256.png", "2AD9E5B0BD28DDFF569DBD756A551FE8E681B67EB72A83BB027434E1BE24122B")
  "LICENSE.md"                                   = @("reshade-shaders\Licenses\LumeniteFX-LICENSE.md", "E7DB77F66F2D17B832823A93EF9350C4E475C5887E13638B5DD1160FF0BA2F28")
  "NOTICE"                                       = @("reshade-shaders\Licenses\LumeniteFX-NOTICE", "DABC90A3C5C463CEFE33B0252F0D8D383B88E9669532412AE13568DCBDEAB0BB")
}
$RSH_FILES = [ordered]@{
  "ReShade.fxh"   = "6DABFBBAF968C3871905D2EA17F96572FF7B1CEC01310B5D0E5252B66B30174F"
  "ReShadeUI.fxh" = "78ADF672DF47460297EB9FE6DD238D2AAFA24510B52B84FEB1A745DFF70EB901"
}
$RENO47_SHA = "D5ADF82EB44B065F4C590AC91FE824BAB07AFEA0EB9F994BDE936710C8593952"   # RenoDX DLSS5 v4.7: the build gc2pc's F1 settings know

# ---------------------------------------------------------------------------------------------- helpers
function Say($m, $c = "Gray") { Write-Host $m -ForegroundColor $c }
function Step($m) { Write-Host ""; Write-Host "=== $m" -ForegroundColor Cyan }
function Hash($p) { (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToUpperInvariant() }
function Ask($q, $default = $true) {
  if ($Yes) { return $default }
  $s = if ($default) { "[Y/n]" } else { "[y/N]" }
  $a = Read-Host "$q $s"
  if (-not $a) { return $default }
  return $a.Trim().ToLower().StartsWith("y")
}
function Finish($code) {
  try { Stop-Transcript | Out-Null } catch {}
  if (-not $Yes) { Write-Host ""; Read-Host "Press Enter to close" | Out-Null }
  exit $code
}
function Get-Download($url, $name, $sha) {   # into the cache; a cached file with the right SHA-256 is used again
  New-Item -ItemType Directory -Force $cache | Out-Null
  $dst = Join-Path $cache $name
  if ($sha -and (Test-Path -LiteralPath $dst) -and (Hash $dst) -eq $sha) { Say "  $name (already downloaded)"; return $dst }
  Say "  downloading $url"
  $part = "$dst.part"
  Invoke-WebRequest -Uri $url -OutFile $part -UseBasicParsing
  if ($sha -and (Hash $part) -ne $sha) { Remove-Item -LiteralPath $part -Force; throw "$name has the wrong checksum (expected $sha). The download was changed or damaged; nothing was installed." }
  Move-Item -LiteralPath $part $dst -Force
  return $dst
}
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
function Expand-One($zipPath, $inner, $dst, $sha) {   # one file out of a zip ('\' and '/' both accepted; a top folder is skipped)
  $z = [System.IO.Compression.ZipFile]::OpenRead($zipPath)
  try {
    $want = $inner.Replace("\", "/").ToLower()
    $e = $null
    foreach ($x in $z.Entries) {
      $n = $x.FullName.Replace("\", "/").ToLower()
      if ($n -eq $want -or $n.EndsWith("/" + $want)) { $e = $x; break }
    }
    if (-not $e) { throw "$inner is not in $(Split-Path $zipPath -Leaf)" }
    New-Item -ItemType Directory -Force (Split-Path $dst -Parent) | Out-Null
    $in = $e.Open(); $out = [System.IO.File]::Create($dst)
    try { $in.CopyTo($out) } finally { $out.Close(); $in.Close() }
  } finally { $z.Dispose() }
  if ($sha -and (Hash $dst) -ne $sha) { throw "$inner from $(Split-Path $zipPath -Leaf) has the wrong checksum" }
}
function Test-NvidiaSigned($p) {
  try {
    $s = Get-AuthenticodeSignature -LiteralPath $p
    return ($s.Status -eq "Valid" -and $s.SignerCertificate -and $s.SignerCertificate.Subject -match "NVIDIA")
  } catch { return $false }
}
function Pick-File($title, $filter) {
  try {
    Add-Type -AssemblyName System.Windows.Forms
    $d = New-Object System.Windows.Forms.OpenFileDialog; $d.Title = $title; $d.Filter = $filter
    if ($d.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) { return $d.FileName }
  } catch { Say "  (the file picker could not open: $($_.Exception.Message))" Yellow }
  return $null
}
function Get-ConvertIniText($key) {
  $p = Join-Path $root "convert.ini"; if (-not (Test-Path $p)) { return "" }
  foreach ($l in Get-Content $p) {
    $t = $l.Trim(); if (-not $t -or $t.StartsWith(";") -or $t.StartsWith("#")) { continue }
    $i = $t.IndexOf("="); if ($i -lt 1) { continue }
    if ($t.Substring(0, $i).Trim().ToLower() -eq $key) { return $t.Substring($i + 1).Trim().Trim('"') }
  }
  return ""
}

if ($env:GC2PC_NO_DLSSSETUP) { Say "GC2PC_NO_DLSSSETUP=1: DLSS Setup does nothing." Yellow; Finish 0 }
Say "gc2pc DLSS Setup" White
Say "Makes gc2pc's DLSS pack from public sources and puts it into your converted games.  Log: $log"

# ---------------------------------------------------------------------------------------------- 1. graphics card
Step "1/6  Graphics card"
$gpus = @(Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue)
foreach ($g in $gpus) { Say "  found: $($g.Name)  (driver $($g.DriverVersion))" }
$nv = @($gpus | Where-Object { $_.PNPDeviceID -match "VEN_10DE" -or $_.AdapterCompatibility -match "NVIDIA" })
$rtx = @($nv | Where-Object { $_.Name -match "RTX" })
if (-not $nv.Count) { Say "No NVIDIA graphics card was found.  DLSS needs an NVIDIA RTX card; nothing was installed." Yellow; Finish 1 }
if (-not $rtx.Count) { Say "Your NVIDIA card ($($nv[0].Name)) has no Tensor cores (not an RTX card).  DLSS needs an RTX card; nothing was installed." Yellow; Finish 1 }
$gpu = $rtx[0]
$gen = 0; if ($gpu.Name -match "RTX\s*(?:PRO\s*)?(\d)0\d0") { $gen = [int]$Matches[1] * 10 }
$drv = ""; $dv = [string]$gpu.DriverVersion -replace "[^0-9]", ""; if ($dv.Length -ge 5) { $d5 = $dv.Substring($dv.Length - 5); $drv = "$($d5.Substring(0, 3)).$($d5.Substring(3))" }
$genText = if ($gen) { "RTX $gen series" } else { "RTX (series not recognised)" }
Say "  using: $($gpu.Name) - $genText, NVIDIA driver $drv" Green
if ($gen -and $gen -lt 50) { Say "  DLSS anti-aliasing / upscaling works on this card.  NVIDIA's own neural-rendering file runs only on RTX 50 cards (see README, DLSS)." }

# ---------------------------------------------------------------------------------------------- 2. ReShade (gc2pc build)
Step "2/6  ReShade (gc2pc's own build of ReShade 6.8.0)"
$rs = Join-Path $setupDir "ReShade64.dll"
function Test-OurReShade($p) { if (-not (Test-Path -LiteralPath $p)) { return $false }; $v = (Get-Item -LiteralPath $p).VersionInfo; return ($v.ProductName -match "ReShade" -and $v.FileDescription -match "gc2pc build") }
if (-not (Test-OurReShade $rs)) {
  Say "  gc2pc's ReShade build is not here yet.  It is built from ReShade's own source (crosire, BSD licence) with Git, Python and"
  Say "  the Visual Studio Build Tools (the converter installs them).  This takes a few minutes, once."
  if (-not (Ask "  Build it now?")) { Say "Nothing was installed." Yellow; Finish 1 }
  try { & (Join-Path $root "source\reshade_fork\Build-ReShade.ps1") -Out $setupDir } catch { Say "  The ReShade build failed: $($_.Exception.Message)" Red; Finish 1 }
  if (-not (Test-OurReShade $rs)) { Say "  The ReShade build did not produce $rs" Red; Finish 1 }
}
$rsv = (Get-Item -LiteralPath $rs).VersionInfo
Say "  $rs  ($($rsv.FileVersion), $($rsv.FileDescription))" Green

# ---------------------------------------------------------------------------------------------- 3. NVIDIA DLSS
Step "3/6  NVIDIA DLSS (nvngx_dlss.dll 310.9.16, from NVIDIA's GitHub)"
Say "  nvngx_dlss.dll is NVIDIA's DLSS runtime.  It is downloaded from NVIDIA's own repository (github.com/NVIDIA/DLSS) and is"
Say "  used under NVIDIA's DLSS licence (its LICENSE.txt is saved next to it in the pack: dlss_pack\reshade-shaders\Licenses\)."
if (-not (Ask "  Download it and agree to NVIDIA's licence?")) { Say "Nothing was installed (DLSS needs this file)." Yellow; Finish 1 }
try {
  $dlss = Get-Download $PIN.DlssUrl "nvngx_dlss_310.9.16.dll" $PIN.DlssSha
  $dlssLic = Get-Download $PIN.DlssLicUrl "NVIDIA-DLSS-LICENSE.txt" $PIN.DlssLicSha
} catch { Say "  $($_.Exception.Message)" Red; Finish 1 }
if (-not (Test-NvidiaSigned $dlss)) { Say "  nvngx_dlss.dll does not carry a valid NVIDIA signature; nothing was installed." Red; Finish 1 }
Say "  nvngx_dlss.dll: NVIDIA signature valid" Green

# ---------------------------------------------------------------------------------------------- 4. Feeder, LumeniteFX, ReShade headers
Step "4/6  DLSS5-Feeder 0.15.1, LumeniteFX, ReShade shader headers"
if (Test-Path $newPack) { Remove-Item $newPack -Recurse -Force }
New-Item -ItemType Directory -Force $newPack | Out-Null
try {
  $feedZip = Get-Download $PIN.FeedUrl "DLSS5-Feeder-0.15.1.zip" $PIN.FeedSha
  foreach ($f in $FEED_FILES.Keys) { Expand-One $feedZip $f (Join-Path $newPack $f) $FEED_FILES[$f] }
  $feedLic = Get-Download $PIN.FeedLicUrl "DLSS5-Feeder-LICENSE.txt" $PIN.FeedLicSha
  $lumZip = Get-Download $PIN.LumUrl "LumeniteFX-f8cbbb4.zip" $null
  foreach ($k in $LUM_FILES.Keys) { Expand-One $lumZip $k (Join-Path $newPack $LUM_FILES[$k][0]) $LUM_FILES[$k][1] }
  foreach ($k in $RSH_FILES.Keys) {
    $p = Get-Download ($PIN.RsHeadUrl + $k) $k $RSH_FILES[$k]
    Copy-Item -LiteralPath $p (Join-Path $newPack "reshade-shaders\Shaders\$k") -Force
  }
} catch { Say "  $($_.Exception.Message)" Red; Remove-Item $newPack -Recurse -Force -ErrorAction SilentlyContinue; Finish 1 }
$lic = Join-Path $newPack "reshade-shaders\Licenses"; New-Item -ItemType Directory -Force $lic | Out-Null
Copy-Item -LiteralPath $rs (Join-Path $newPack "ReShade64.dll") -Force
Copy-Item -LiteralPath $dlss (Join-Path $newPack "nvngx_dlss.dll") -Force
Copy-Item -LiteralPath $dlssLic (Join-Path $lic "NVIDIA-DLSS-LICENSE.txt") -Force
Copy-Item -LiteralPath $feedLic (Join-Path $lic "DLSS5-Feeder-LICENSE.txt") -Force
$rsLic = Join-Path $setupDir "ReShade-LICENSE.md"; if (Test-Path $rsLic) { Copy-Item -LiteralPath $rsLic (Join-Path $lic "ReShade-LICENSE.md") -Force }
Say "  all files downloaded and checked (SHA-256)" Green

# ---------------------------------------------------------------------------------------------- 5. neural rendering (optional)
Step "5/6  Neural rendering (optional)"
Say "  Neural rendering needs two files that gc2pc does not include or download:"
Say "    nvngx_dlssnr.dll       NVIDIA's DLSS 5 neural-rendering runtime (about 160 MB)"
Say "    renodx-dlss5.addon64   the RenoDX DLSS 5 ReShade add-on (v4.7 is the version gc2pc's F1 settings are made for)"
Say "  Without them, DLSS anti-aliasing / upscaling still works; only the F1 Lighting option stays off."
$nrDll = $null; $nrReno = $null; $nrNote = "not installed"
if (-not $NoNeural) {
  # where to look: the DLSS folder next to gc2pc (portable build), the old pack, convert.ini dlss_source
  $places = @()
  $places += Join-Path (Split-Path $root -Parent) "DLSS"
  if (Test-Path $pack) { $places += $pack }
  $ds = Get-ConvertIniText "dlss_source"; if ($ds) { $places += $ds }
  function Find-In($name) { foreach ($d in $places) { $p = Join-Path $d $name; if (Test-Path -LiteralPath $p) { return $p } }; return $null }

  # nvngx_dlssnr.dll
  $cand = if ($NeuralFile) { $NeuralFile } else { Find-In "nvngx_dlssnr.dll" }
  if (-not $cand -and (Ask "  Look for NVIDIA's signed nvngx_dlssnr.dll in your installed games (Steam, Epic, GOG, Xbox)? It can take a minute.")) {
    $libs = @()
    try { $sp = (Get-ItemProperty "HKCU:\Software\Valve\Steam" -ErrorAction Stop).SteamPath
          if ($sp) { $libs += Join-Path $sp "steamapps\common"
                     $vdf = Join-Path $sp "steamapps\libraryfolders.vdf"
                     if (Test-Path $vdf) { foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) { $libs += Join-Path ($m.Groups[1].Value -replace '\\\\', '\') "steamapps\common" } } } } catch {}
    try { foreach ($f in Get-ChildItem "$env:ProgramData\Epic\EpicGamesLauncher\Data\Manifests\*.item" -ErrorAction Stop) { $j = Get-Content $f.FullName -Raw | ConvertFrom-Json; if ($j.InstallLocation) { $libs += $j.InstallLocation } } } catch {}
    foreach ($k in @("HKLM:\SOFTWARE\WOW6432Node\GOG.com\Games", "HKLM:\SOFTWARE\GOG.com\Games")) { try { foreach ($g in Get-ChildItem $k -ErrorAction Stop) { $p = (Get-ItemProperty $g.PSPath).path; if ($p) { $libs += $p } } } catch {} }
    foreach ($dr in Get-PSDrive -PSProvider FileSystem) { $x = Join-Path $dr.Root "XboxGames"; if (Test-Path $x) { $libs += $x } }
    $found = @()
    foreach ($l in ($libs | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -Unique)) {
      Say "  searching $l"
      foreach ($f in Get-ChildItem -LiteralPath $l -Filter "nvngx_dlssnr.dll" -Recurse -Depth 6 -File -ErrorAction SilentlyContinue) {
        if (Test-NvidiaSigned $f.FullName) { $found += $f }
      }
    }
    if ($found.Count) {
      $best = $found | Sort-Object { $v = (([string]$_.VersionInfo.FileVersion) -replace ",", ".") -replace "[^0-9.]", ""; try { [version]$v } catch { [version]"0.0" } } -Descending | Select-Object -First 1
      Say "  found NVIDIA's signed copy: $($best.FullName) ($($best.VersionInfo.FileVersion))" Green
      $cand = $best.FullName
    } else { Say "  no signed nvngx_dlssnr.dll was found in your games." }
  }
  if (-not $cand -and -not $Yes -and (Ask "  Pick nvngx_dlssnr.dll yourself?" $false)) { $cand = Pick-File "Choose nvngx_dlssnr.dll" "nvngx_dlssnr.dll|nvngx_dlssnr.dll|DLL files|*.dll" }
  if ($cand -and (Test-Path -LiteralPath $cand)) {
    $vi = (Get-Item -LiteralPath $cand).VersionInfo
    if ($vi.ProductName -notmatch "DLSSNR") { Say "  $cand is not NVIDIA's DLSSNR runtime (product '$($vi.ProductName)'); not used." Yellow }
    else {
      $signed = Test-NvidiaSigned $cand
      $kind = if ($signed) { "signed by NVIDIA" } else { "NOT signed by NVIDIA (a modified file; not made or supported by NVIDIA or gc2pc)" }
      Say "  nvngx_dlssnr.dll: $cand  ($($vi.FileVersion), $kind)"
      if ($signed -and $gen -and $gen -lt 50) { Say "  Note: NVIDIA's own file runs neural rendering only on RTX 50 cards; on your RTX $gen card that pass will fail." Yellow }
      if (Ask "  Use this file for neural rendering?") { $nrDll = $cand }
    }
  }
  # renodx-dlss5.addon64
  $cand = if ($RenoFile) { $RenoFile } else { Find-In "renodx-dlss5.addon64" }
  if (-not $cand -and $nrDll -and -not $Yes -and (Ask "  Pick renodx-dlss5.addon64 yourself?" $false)) { $cand = Pick-File "Choose renodx-dlss5.addon64" "RenoDX add-on|renodx-dlss5*.addon64|All files|*.*" }
  if ($cand -and (Test-Path -LiteralPath $cand)) {
    $is47 = (Hash $cand) -eq $RENO47_SHA
    Say "  renodx-dlss5.addon64: $cand  ($(if ($is47) { 'v4.7, the version gc2pc knows' } else { 'not the v4.7 build gc2pc knows: F1 Lighting on/off still works, its other settings apply after a restart' }))"
    if (Ask "  Use this file for neural rendering?") { $nrReno = $cand }
  }
  if ($nrDll -and $nrReno) {
    Copy-Item -LiteralPath $nrDll (Join-Path $newPack "nvngx_dlssnr.dll") -Force
    Copy-Item -LiteralPath $nrReno (Join-Path $newPack "renodx-dlss5.addon64") -Force
    $nrNote = "installed"
    Say "  neural rendering files added to the pack" Green
  } elseif ($nrDll -or $nrReno) {
    $nrNote = "needs both files"
    Say "  Neural rendering needs both files; only one was chosen, so neither is used." Yellow
  } else { Say "  no neural-rendering files: DLSS works, the F1 Lighting option stays off." }
} else { Say "  skipped (-NoNeural)" }

# ---------------------------------------------------------------------------------------------- 6. the pack, and the games
Step "6/6  gc2pc\dlss_pack and your converted games"
$lines = @("source=DLSS Setup", "made=$((Get-Date).ToString('yyyy-MM-dd HH:mm'))", "gpu=$($gpu.Name) ($genText, driver $drv)", "neural=$nrNote")
foreach ($f in Get-ChildItem $newPack -Recurse -File) { $lines += "$($f.FullName.Substring($newPack.Length + 1))  $($f.Length) bytes  $($f.VersionInfo.ProductName) $($f.VersionInfo.FileVersion)".TrimEnd() }
Set-Content (Join-Path $newPack "pack.txt") $lines
if (Test-Path $oldPack) { Remove-Item $oldPack -Recurse -Force }
if (Test-Path $pack) { Move-Item -LiteralPath $pack $oldPack }
Move-Item -LiteralPath $newPack $pack
if (Test-Path $oldPack) { Remove-Item $oldPack -Recurse -Force -ErrorAction SilentlyContinue }
Say "  $pack ready ($((Get-ChildItem $pack -Recurse -File).Count - 1) files)" Green

$n = 0
if ($NoGames) { Say "  -NoGames: the games are not changed (the next conversion puts the pack in)." }
elseif ((Get-ConvertIniText "dlss_pack") -eq "0") { Say "  convert.ini dlss_pack=0: the pack is not put into the games." }
else {
  $ports = Join-Path $root "Ports"; $busy = @()
  foreach ($app in @(Get-ChildItem $ports -Directory -ErrorAction SilentlyContinue)) {
    if (-not (Get-ChildItem $app.FullName -Filter "*.exe" -File -ErrorAction SilentlyContinue)) { continue }
    $ok = $true
    foreach ($f in Get-ChildItem $pack -Recurse -File) {
      if ($f.Name -eq "pack.txt") { continue }
      $rel = $f.FullName.Substring($pack.Length + 1); $dst = Join-Path $app.FullName $rel
      try {
        New-Item -ItemType Directory -Force (Split-Path $dst -Parent) | Out-Null
        if (Test-Path -LiteralPath $dst) { Remove-Item -LiteralPath $dst -Force -ErrorAction Stop }
        try { New-Item -ItemType HardLink -Path $dst -Value $f.FullName -ErrorAction Stop | Out-Null } catch { Copy-Item -LiteralPath $f.FullName $dst -Force -ErrorAction Stop }
      } catch { $ok = $false }
    }
    if ($ok) { $n++ } else { $busy += $app.Name }
  }
  Say "  put into $n converted game(s); games converted later get it from the converter" Green
  if ($busy.Count) { Say "  not updated (a file was in use - is the game running?): $($busy -join ', ').  Close it and run DLSS Setup again." Yellow }
}

Step "Done"
Say "  Graphics card: $($gpu.Name) ($genText)"
Say "  DLSS (anti-aliasing / upscaling): ready" Green
Say "  Neural rendering: $nrNote"
Say "  In a game: F1 > DLSS Settings > DLSS: On, then restart the game.  Or Universal settings > DLSS 5: On for every game."
Finish 0
