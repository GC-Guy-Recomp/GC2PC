<#
 gc2pc - GameCube to PC: converts games into native Windows programs (static recompilation, no emulator).
 Installs the build tools if missing (Python, Git, CMake, Visual Studio Build Tools with Clang), then translates and
 builds each game.  Usually started from the gc2pc launcher; it can also be run by hand:
   Installer.ps1 -Games <path>...   convert these games (extracted disc folders or .iso/.gcm files)
   Installer.ps1 -Queue             convert the games listed in queue.txt (written by the launcher)
   Installer.ps1 -Menu <bios.bin>   make the GameCube Menu (GameCubeMenu.exe in this folder) from your own GameCube BIOS file (T99z58/T99z59)
   Installer.ps1 -GbaQueue          convert the Game Boy Advance games listed in gba_queue.txt (written by the GameCube Menu, T99z82)
                                    (T99z85: and Game Boy / Game Boy Color games: gba.json "system" GB or GBC)
 Speed settings: convert.ini next to this script (created with the defaults on the first run).
#>
param([string[]]$Games = @(), [switch]$Queue, [string]$WorkerList = "", [int]$WorkerId = 0, [string]$Menu = "", [switch]$GbaQueue)
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$log = if ($WorkerList) { Join-Path $root "installer_w$WorkerId.log" } else { Join-Path $root "installer.log" }   # a parallel worker keeps its own log
$statusDir = Join-Path $root "status"; New-Item -ItemType Directory -Force $statusDir | Out-Null
Start-Transcript -Path $log -Force | Out-Null
function Step($m) { Write-Host ""; Write-Host "=== $m" -ForegroundColor Cyan }
function Refresh-Path { $env:Path = [Environment]::GetEnvironmentVariable("Path", "Machine") + ";" + [Environment]::GetEnvironmentVariable("Path", "User") }
function Have($c) { [bool](Get-Command $c -ErrorAction SilentlyContinue) }
function Find-Python {
  foreach ($c in @("py", "python", "python3")) {
    if (Have $c) { try { $v = & $c -c "import sys;print(sys.version_info[0]*100+sys.version_info[1])" 2>$null; if ($LASTEXITCODE -eq 0 -and [int]$v -ge 309) { return $c } } catch {} }
  }
  return $null
}
function Find-VS {
  $vw = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
  if (-not (Test-Path $vw)) { return $null }
  $p = & $vw -latest -products * -version "[17.0,18.0)" -requires Microsoft.VisualStudio.Component.VC.Llvm.ClangToolset Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
  if ($p) { return ($p | Select-Object -First 1) } else { return $null }
}
function Read-Id($path) {   # game ID + title from an extracted folder (sys\boot.bin) or a disc image
  $f = if (Test-Path $path -PathType Container) { Join-Path $path "sys\boot.bin" } else { $path }
  if (-not (Test-Path $f)) { return $null }
  $s = [System.IO.File]::OpenRead($f); $b = New-Object byte[] 0x60; [void]$s.Read($b, 0, 0x60); $s.Close()
  $id = [System.Text.Encoding]::ASCII.GetString($b, 0, 6)
  $t = [System.Text.Encoding]::GetEncoding(28591).GetString($b, 0x20, 0x40).Split([char]0)[0].Trim()
  return [pscustomobject]@{ Id = $id; Title = $t; Disc = [int]$b[6] }   # Disc: 0 = disc 1, 1 = disc 2 (boot.bin byte 6)
}
function Set-Status($name, $id, $state, $msg) {
  if ($script:menuBuild) { return }   # T99z58: the GameCube Menu is not a game: the gc2pc launcher's list must not show it
  @{ name = $name; id = $id; state = $state; message = $msg; time = (Get-Date).ToString("yyyy-MM-dd HH:mm") } | ConvertTo-Json | Set-Content (Join-Path $statusDir "$name.json")
}
# T79: every game is converted on its own, the same way.  No list of "supported" games, no game converted first for the others,
# no other disc read.  The only table keyed by a game ID is where a public project publishes that same disc's own function
# names (optional; used only when its recorded checksum matches the disc exactly).
$DECOMPS = @{ "GMSE01" = "https://github.com/doldecomp/sms.git"; "GALE01" = "https://github.com/doldecomp/melee.git";
              "GZLE01" = "https://github.com/zeldaret/tww.git"; "GPIE01" = "https://github.com/projectPiki/pikmin.git";
              "GMPE01" = "https://github.com/mariopartyrd/marioparty4.git"; "GPVE01" = "https://github.com/doldecomp/pikmin2.git";
              "GZ2E01" = "https://github.com/zeldaret/tp.git"; "GYQE01" = "https://github.com/roeming/mssbdecomp.git";
              "G8ME01" = "https://github.com/doldecomp/ttyd.git" }   # (T81: describes another region of the same game; its names are carried over by alignment)
function Get-DecompDir($id) {   # where this game's own symbol project is (or would be) kept; $null when no project describes it
  if (-not $DECOMPS.ContainsKey([string]$id)) { return $null }
  $nm = [System.IO.Path]::GetFileNameWithoutExtension($DECOMPS[[string]$id])
  foreach ($o in @($nm, "${nm}_decomp")) { $old = Join-Path $root ".cache\$o"; if (Test-Path (Join-Path $old "config")) { return $old } }   # (fetched by an earlier version)
  return (Join-Path $root ".cache\decomps\$nm")
}
$romDir = Join-Path (Split-Path $root -Parent) "Roms\GC"

# ---------------------------------------------------------------- conversion speed settings (convert.ini)
function Read-ConvertIni {
  $p = Join-Path $root "convert.ini"
  if (-not (Test-Path $p)) {
    Set-Content -Path $p -Value @(
      "; gc2pc conversion speed settings, read by ""Convert again"" (Installer.ps1).  Delete this file to get the defaults back.",
      "",
      "; How many games are converted at the same time.  1 = one after another (the old way).",
      "; Each one needs a few GB of memory while it compiles; raise it if your PC has memory to spare.",
      "parallel_games=2",
      "",
      "; 1 = a game whose disc and translator have not changed since its last conversion is not translated again;",
      ";     only the build runs (the usual case after a runtime fix).  0 = always translate.",
      "skip_unchanged_translation=1",
      "",
      "; Compiler processes per game.  0 = automatic: the processor's threads shared between the games converted at once.",
      "build_threads=0",
      "",
      "; 1 = compile several files of the same part at once (the game's own code is dozens of large files).  0 = one at a time.",
      "parallel_compile=1",
      "",
      "; DLSS 5 (T99z49): a game folder where the DLSS AiO swapper installed ReShade + DLSS5-Feeder (DirectX 11).  Its files become",
      "; gc2pc's DLSS pack (dlss_pack\), which every conversion puts into the game's folder.  F1 > DLSS Settings turns it on.",
      "dlss_source=",
      "; 1 = put the DLSS pack into each converted game.  0 = don't.",
      "dlss_pack=1")
  }
  $c = @{ parallel_games = 2; skip_unchanged_translation = 1; build_threads = 0; parallel_compile = 1 }
  foreach ($l in Get-Content $p) {
    $t = $l.Trim(); if (-not $t -or $t.StartsWith(";") -or $t.StartsWith("#")) { continue }
    $i = $t.IndexOf("="); if ($i -lt 1) { continue }
    $k = $t.Substring(0, $i).Trim().ToLower(); $v = $t.Substring($i + 1).Trim(); $num = 0
    if ([int]::TryParse($v, [ref]$num)) { $c[$k] = $num }
  }
  if ($c["parallel_games"] -lt 1) { $c["parallel_games"] = 1 }
  return [pscustomobject]$c
}
function Get-ConvertIniText($key) {   # a text value from convert.ini ("" when missing)
  $p = Join-Path $root "convert.ini"; if (-not (Test-Path $p)) { return "" }
  foreach ($l in Get-Content $p) {
    $t = $l.Trim(); if (-not $t -or $t.StartsWith(";") -or $t.StartsWith("#")) { continue }
    $i = $t.IndexOf("="); if ($i -lt 1) { continue }
    if ($t.Substring(0, $i).Trim().ToLower() -eq $key) { return $t.Substring($i + 1).Trim().Trim('"') }
  }
  return ""
}
# T99z49 gc2pc_dlss: the DLSS pack (gc2pc\dlss_pack\) is made once from a game folder where the DLSS AiO swapper installed its
# Feeder route for DirectX 11 (convert.ini dlss_source).  ReShade's dxgi.dll is kept as ReShade64.dll: the game loads it itself,
# and only when DLSS is on in its settings.  Left out: the swapper's own overlay add-on (needs the swapper running), its
# backups and checker script, the settings files (the game writes those) and the game's own files.
# T99z90 gc2pc_dlssnropt: the two neural-rendering files (renodx-dlss5.addon64, nvngx_dlssnr.dll) are optional: without them
# DLSS (anti-aliasing / upscaling) works and only neural rendering is off.  They are copied when the source has them.
$script:DLSS_NEED = @("dlss5-feed.addon64", "nvngx_dlss.dll", "reshade-shaders\Shaders\DLSS5_Feed.fx")
$script:DLSS_OPTIONAL = @("renodx-dlss5.addon64", "nvngx_dlssnr.dll")
# T99z86 gc2pc_dlssfolder: with no dlss_source, the DLSS folder next to gc2pc (..\DLSS, made by the portable build) is used when the
# user put the files there (ReShade64.dll or the swapper's dxgi.dll, nvngx_dlss.dll, ...).  GC2PC_NO_DLSSFOLDER=1: dlss_source only.
function Update-DlssPack {
  $src = Get-ConvertIniText "dlss_source"; $pack = Join-Path $root "dlss_pack"
  # T99z90 gc2pc_dlsssetup: a pack made by DLSS Setup (DLSS_Setup.ps1) is kept; only an explicit dlss_source replaces it
  $stamp0 = Join-Path $pack "pack.txt"
  if (-not $src -and (Test-Path $stamp0) -and ((Get-Content $stamp0 | Select-Object -First 1) -eq "source=DLSS Setup")) { return }
  if (-not $src -and -not $env:GC2PC_NO_DLSSFOLDER) {
    $d = Join-Path (Split-Path $root -Parent) "DLSS"
    if (Test-Path -LiteralPath (Join-Path $d "nvngx_dlss.dll")) { $src = $d }
  }
  if (-not $src) { return }
  if (-not (Test-Path -LiteralPath $src)) { Write-Host "DLSS pack: convert.ini dlss_source folder not found: $src" -ForegroundColor Yellow; return }
  $stamp = Join-Path $pack "pack.txt"
  $ok = (Test-Path $stamp) -and ((Get-Content $stamp | Select-Object -First 1) -eq "source=$src") -and (Test-Path (Join-Path $pack "ReShade64.dll"))
  foreach ($f in $script:DLSS_NEED) { if (-not (Test-Path (Join-Path $pack $f))) { $ok = $false } }
  if ($ok) { return }
  Step "DLSS pack: copying from $src"
  $rs = Join-Path $src "ReShade64.dll"; if (-not (Test-Path -LiteralPath $rs)) { $rs = Join-Path $src "dxgi.dll" }
  if (-not (Test-Path -LiteralPath $rs) -or ((Get-Item -LiteralPath $rs).VersionInfo.ProductName -notmatch "ReShade")) { Write-Host "  no ReShade dxgi.dll / ReShade64.dll in $src - DLSS pack not made" -ForegroundColor Yellow; return }
  foreach ($f in $script:DLSS_NEED) { if (-not (Test-Path -LiteralPath (Join-Path $src $f))) { Write-Host "  $f is missing in $src - DLSS pack not made" -ForegroundColor Yellow; return } }
  if (Test-Path $pack) { Remove-Item $pack -Recurse -Force }
  New-Item -ItemType Directory -Force $pack | Out-Null
  Copy-Item -LiteralPath $rs (Join-Path $pack "ReShade64.dll") -Force
  foreach ($f in @("dlss5-feed.addon64", "nvngx_dlss.dll")) { Copy-Item -LiteralPath (Join-Path $src $f) (Join-Path $pack $f) -Force }
  $nr = 0; foreach ($f in $script:DLSS_OPTIONAL) { if (Test-Path -LiteralPath (Join-Path $src $f)) { $nr++ } }
  if ($nr -eq 2) { foreach ($f in $script:DLSS_OPTIONAL) { Copy-Item -LiteralPath (Join-Path $src $f) (Join-Path $pack $f) -Force } }
  else { Write-Host "  no renodx-dlss5.addon64 + nvngx_dlssnr.dll pair in $src - DLSS works, neural rendering stays off (see README, DLSS)" -ForegroundColor Yellow }
  Copy-Item -LiteralPath (Join-Path $src "reshade-shaders") $pack -Recurse -Force
  $lines = @("source=$src", "made=$((Get-Date).ToString('yyyy-MM-dd HH:mm'))")
  foreach ($f in Get-ChildItem $pack -Recurse -File) { if ($f.Name -ne "pack.txt") { $lines += "$($f.FullName.Substring($pack.Length + 1))  $($f.Length) bytes  $($f.VersionInfo.ProductName) $($f.VersionInfo.FileVersion)".TrimEnd() } }
  Set-Content $stamp $lines
  Write-Host "  DLSS pack ready: $((Get-ChildItem $pack -Recurse -File).Count) files in $pack"
}
# Puts the DLSS pack into a converted game's folder: hard links (no extra disk space; the pack and Ports are on one drive),
# a copy where a link cannot be made.  The game's own ReShade.ini / ReShadePreset.ini / dlss5-feed.cfg are kept.
function Install-DlssPack($app) {
  $pack = Join-Path $root "dlss_pack"
  if (-not (Test-Path (Join-Path $pack "ReShade64.dll"))) { return }
  if ((Get-ConvertIniText "dlss_pack") -eq "0") { return }
  $n = 0; $copied = 0
  foreach ($f in Get-ChildItem $pack -Recurse -File) {
    if ($f.Name -eq "pack.txt") { continue }
    $rel = $f.FullName.Substring($pack.Length + 1); $dst = Join-Path $app $rel
    New-Item -ItemType Directory -Force (Split-Path $dst -Parent) | Out-Null
    if (Test-Path -LiteralPath $dst) { Remove-Item -LiteralPath $dst -Force }
    try { New-Item -ItemType HardLink -Path $dst -Value $f.FullName -ErrorAction Stop | Out-Null } catch { Copy-Item -LiteralPath $f.FullName $dst -Force; $copied++ }
    $n++
  }
  Write-Host "  DLSS pack: $n files ($copied copied, the rest linked)"
}
# Everything the translator reads, as one fingerprint: its own code (source\tools, source\recomp), the disc folder (including
# the code the game dumped while running, gc2pc_overlays), this game's own symbol project if there is one, its arguments and the
# GC2PC_* switches.  File sizes and dates are used; the dumped-code files by content, because the game rewrites them.
function Get-TranslateStamp($g, $targs) {
  $sb = New-Object System.Text.StringBuilder
  [void]$sb.AppendLine("args|" + ($targs -join "|"))
  foreach ($e in (Get-ChildItem env: | Where-Object { $_.Name -like "GC2PC_*" } | Sort-Object Name)) { [void]$sb.AppendLine("env|$($e.Name)=$($e.Value)") }
  $cache = Join-Path $root ".cache"
  # the runtime only matters to the translator through the names of the functions it replaces (HLE(name) { ... } in
  # runtime\hle and runtime\gx, read by recomp\gen.py and gen_hle_stubs.py), so a runtime fix alone does not re-translate
  $hle = New-Object 'System.Collections.Generic.SortedSet[string]'
  foreach ($pat in @(@("hle", "*.c"), @("gx", "*.c"), @("gx", "*.cpp"), @("gx", "*.inc"))) {
    foreach ($f in @(Get-ChildItem (Join-Path $root "source\runtime\$($pat[0])") -Filter $pat[1] -File -ErrorAction SilentlyContinue)) {
      if ($f.Name -eq "gx_null.c" -or $f.Name -eq "mock_gx.c") { continue }
      foreach ($m in [regex]::Matches([System.IO.File]::ReadAllText($f.FullName), '\bHLE\((\w+)\)\s*\{')) { [void]$hle.Add($m.Groups[1].Value) }
    }
  }
  [void]$sb.AppendLine("hle|" + ($hle -join ","))
  $roots = @((Join-Path $root "source\tools"), (Join-Path $root "source\recomp"), $g.Dir)
  $dd = Get-DecompDir $g.Id; if ($dd) { $roots += (Join-Path $dd "config") }   # T79: nothing that belongs to another game
  foreach ($r in $roots) {
    if (-not (Test-Path $r)) { [void]$sb.AppendLine("none|$r"); continue }
    $items = @()
    if (Test-Path $r -PathType Leaf) { $items = @(Get-Item $r) }
    else { $items = @(Get-ChildItem $r -Recurse -File -Force -ErrorAction SilentlyContinue | Where-Object { $_.FullName -notmatch '\\(__pycache__|\.git)\\' }) }
    foreach ($f in ($items | Sort-Object FullName)) {
      if ($f.FullName -match '\\gc2pc_overlays\\') { [void]$sb.AppendLine("$($f.FullName)|" + (Get-FileHash $f.FullName -Algorithm SHA256).Hash) }
      else { [void]$sb.AppendLine("$($f.FullName)|$($f.Length)|$($f.LastWriteTimeUtc.Ticks)") }
    }
  }
  $sha = [System.Security.Cryptography.SHA256]::Create()
  return ([System.BitConverter]::ToString($sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($sb.ToString()))) -replace '-', '')
}
function Warm-Shaders($app, $exe) {   # T99z67 gc2pc_warmshaders: the new .exe builds the shaders this game used in earlier runs now, not during its first run
  if ($env:GC2PC_NO_WARMSHADERS -eq "1") { return }
  $p = Join-Path $app "$exe.exe"
  if (-not (Test-Path $p)) { return }
  try {
    $proc = Start-Process -FilePath $p -ArgumentList "--gc2pc-warm-shaders" -WorkingDirectory $app -WindowStyle Minimized -PassThru
    if (-not $proc.WaitForExit(1260000)) {
      Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
      Write-Host "  Shader warm-up stopped after 21 minutes (the game builds the rest while it plays)." -ForegroundColor Yellow
      return
    }
    $wl = Join-Path $app "${exe}_warm.log"
    if (Test-Path $wl) { Get-Content $wl | Select-String -Pattern "^\[warm\]" | Select-Object -First 1 | ForEach-Object { Write-Host "  $($_.Line)" } }
  } catch { Write-Host "  Shader warm-up skipped: $($_.Exception.Message)" -ForegroundColor Yellow }
}
function Convert-Game($g) {   # translate + build one game; $true when it was built
  Step "4/4  $($g.Name) ($($g.Id)): translating and building (the first build also compiles the renderer: 10-30 minutes)"
  Set-Status $g.Name $g.Id "converting" "translating and building"
  try {
    # T65c: the two discs of a game share one ID (Resident Evil 4: G4BE08), so disc 2 gets its own build folder.  Converted at
    # the same time (convert.ini parallel_games) both discs translated into build\G4BE08 at once and disc 2 failed.
    $bk = if ($g.Disc) { "$($g.Id)_disc$([int]$g.Disc + 1)" } else { $g.Id }
    $gen = Join-Path $root "build\$bk\gen"; $bld = Join-Path $root "build\$bk\vs"
    New-Item -ItemType Directory -Force $gen | Out-Null
    $targs = @("-I", (Join-Path $root "source\tools\translate.py"), "--game", $g.Dir, "--out", $gen)
    # translator output goes to build\<id>\translate.log (a PowerShell transcript does not record native programs' output)
    $tlog = Join-Path $root "build\$bk\translate.log"
    $tcmd = (@($py) + ($targs | ForEach-Object { "`"$_`"" })) -join ' '
    # convert.ini skip_unchanged_translation: nothing the translator reads has changed since its last successful run
    $stampFile = Join-Path $root "build\$bk\translate.stamp"
    $skipTr = $false
    if ($script:cfg.skip_unchanged_translation -and (Test-Path $stampFile) -and (Test-Path (Join-Path $gen "func_table.c")) -and (Test-Path (Join-Path $gen "ttyd.img"))) {
      $skipTr = ((Get-Content $stampFile -Raw).Trim() -eq (Get-TranslateStamp $g $targs))
    }
    if ($skipTr) {
      Write-Host "  translation skipped: the disc and the translator are unchanged since the last conversion (convert.ini: skip_unchanged_translation)"
    } else {
      Remove-Item $stampFile -Force -ErrorAction SilentlyContinue
      Write-Host "  translating (translator output: $tlog)"
      cmd /c "$tcmd > `"$tlog`" 2>&1"
      if ($LASTEXITCODE -ne 0) {
        Write-Host "  translator output (last lines, full log: $tlog):" -ForegroundColor Red
        Get-Content $tlog -Tail 25 | ForEach-Object { Write-Host "    $_" }
        throw "translation failed"
      }
      Get-Content $tlog | Select-String -Pattern "^note: .*(not on the disc|empty section)" | ForEach-Object { Write-Host "  $_" }
      Set-Content $stampFile (Get-TranslateStamp $g $targs)
    }
    $exe = ($g.Name -replace '[^A-Za-z0-9]+', ''); if (-not $exe) { $exe = $g.Id }
    $cfgArgs = @("-S", (Join-Path $root "source"), "-B", $bld, "-G", "Visual Studio 17 2022", "-A", "x64", "-T", "ClangCL", "-DTTYD_GEN_DIR=$gen", "-DGAME_EXE_NAME=$exe", "-DGAME_TITLE=$($g.Name)", "--log-level=ERROR")
    $cmVer = [version](((& cmake --version | Select-Object -First 1) -replace '[^0-9.]', '').Trim('.'))
    if ($cmVer -ge [version]"4.4") { $cfgArgs += "-Wno-author" } else { $cfgArgs += "-Wno-dev" }
    & cmake @cfgArgs | Out-Host   # (inside a function its output would otherwise become the function's result)
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed" }
    # compiler output goes to build\<id>\build.log (a PowerShell transcript does not record native programs' output)
    $blog = Join-Path $root "build\$bk\build.log"
    # convert.ini: build_threads (0 = the processor's threads shared between the games built at once); parallel_compile lets
    # one project (the game's own code: dozens of large files) compile several files at the same time
    $bt = [int]$script:cfg.build_threads
    if ($bt -le 0) { $bt = [Math]::Max(2, [int][Math]::Floor([Environment]::ProcessorCount / [Math]::Max(1, $script:parallelNow))) }
    $mt = if ($script:cfg.parallel_compile) { " -- /p:UseMultiToolTask=true /p:EnforceProcessCountAcrossBuilds=true" } else { "" }
    cmd /c "cmake --build `"$bld`" --config Release --parallel $bt$mt > `"$blog`" 2>&1"
    $rc = $LASTEXITCODE
    if ($rc -ne 0) {
      Write-Host "  compiler output (full log: $blog):" -ForegroundColor Red
      Get-Content $blog | Select-String -Pattern "error|fatal|LNK\d+" | Select-Object -First 40 | ForEach-Object { Write-Host "    $_" }
      throw "build failed"
    }
    # T99z59: the GameCube Menu lives in the gc2pc folder itself (its games are in Ports\)
    $app = if ($g.Menu) { $root } else { Join-Path $ports $g.Name }
    $ini = Join-Path $app "$exe.ini"; $oldIni = $null
    if (Test-Path $ini) { $oldIni = Get-Content $ini }
    if ((Test-Path $app) -and -not $g.Menu) {   # (never for the menu: $app is the gc2pc folder)
      # T64b: the last run's logs, F12 captures (gxtrace_N.txt, gxraw_N.bin, shot_N.ppm) and crash dumps are moved to
      # previous_run\ instead of being deleted, so captures taken before a Convert can still be read.  A Convert with nothing
      # new keeps the previous_run folder as it is.  gc2pc_watch.txt (memory the next run should watch after a crash) stays.
      $diagPat = @('*.log', 'gxtrace_*.txt', 'gxraw_*.bin', 'shot_*.ppm', '*.dmp')
      $diag = @(Get-ChildItem $app -File | Where-Object { $n = $_.Name; @($diagPat | Where-Object { $n -like $_ }).Count -gt 0 })
      if ($diag.Count) {
        $prev = Join-Path $app "previous_run"
        if (Test-Path $prev) { Remove-Item $prev -Recurse -Force -ErrorAction SilentlyContinue }
        New-Item -ItemType Directory -Force $prev | Out-Null
        $diag | Move-Item -Destination $prev -Force -ErrorAction SilentlyContinue
      }
      # T99z71: art\ (the GameCube Menu's box art, disc and 3D box pictures) is kept too: converting a game again deleted it.
      Get-ChildItem $app -Exclude "saves", "saves_slotB", "previous_run", "gc2pc_watch.txt", "ReShade.ini", "ReShadePreset.ini", "dlss5-feed.cfg", "launcher.cfg", "sram.bin", "art" | Remove-Item -Recurse -Force   # T62: saves_slotB = what the game wrote to memory card slot B; T99z49: the DLSS settings files
    }
    New-Item -ItemType Directory -Force $app | Out-Null
    if ($g.Menu) {
      Copy-Item (Join-Path $bld "Release\*") $app -Recurse -Force -Exclude "*.lib"
      $oldMenu = Join-Path $ports "GameCube Menu"   # T99z58 put it in Ports\GameCube Menu: its settings come along
      foreach ($k in "sram.bin", "launcher.cfg") { $o = Join-Path $oldMenu $k; if ((Test-Path $o) -and -not (Test-Path (Join-Path $app $k))) { Copy-Item $o $app } }
      if (Test-Path $oldMenu) { Write-Host "  The old Ports\GameCube Menu folder is no longer used; you can delete it." -ForegroundColor Yellow }
    } else { Copy-Item (Join-Path $bld "Release\*") $app -Recurse -Force }
    foreach ($f in 'dxil.dll', 'dxcompiler.dll') { Remove-Item (Join-Path $app $f) -Force -ErrorAction SilentlyContinue }
    if (-not $g.Menu) { try { Install-DlssPack $app } catch { Write-Host "  DLSS pack not installed: $($_.Exception.Message)" -ForegroundColor Yellow } }   # T99z49 (not for the GameCube Menu)
    if ($oldIni) { Set-Content $ini $oldIni }
    (Get-Content $ini) -replace '^game_dir=.*$', ("game_dir=" + ($g.Dir -replace '\\', '/')) -replace '^texture_pack=.*$', "texture_pack=../../TexturePacks/$($g.Id)" | Set-Content $ini
    if (Test-Path (Join-Path $gen "banner.png")) { Copy-Item (Join-Path $gen "banner.png") $app -Force }
    if (-not $g.Menu) { Warm-Shaders $app $exe }   # T99z67
    if ($g.Menu) {   # T99z58: no port.json / status: the GameCube Menu is not one of the games (the gc2pc launcher does not list it)
      Set-Content -Path (Join-Path $root "Play - GameCube Menu.bat") -Value "@echo off`r`ncd /d `"%~dp0`"`r`nstart `"`" $exe.exe`r`n"
      Write-Host "  GameCube Menu ready: Play - GameCube Menu.bat" -ForegroundColor Green
      return $true
    }
    New-Item -ItemType Directory -Force (Join-Path $root "TexturePacks\$($g.Id)") | Out-Null
    @{ id = $g.Id; title = $g.Title; name = $g.Name; exe = "$exe.exe"; source = $g.Dir; built = (Get-Date).ToString("yyyy-MM-dd HH:mm") } | ConvertTo-Json | Set-Content (Join-Path $app "port.json")
    Set-Content -Path (Join-Path $root "Play - $($g.Name).bat") -Value "@echo off`r`ncd /d `"%~dp0Ports\$($g.Name)`"`r`nstart `"`" $exe.exe`r`n"
    Set-Status $g.Name $g.Id "built" "ready to play"
    return $true
  } catch {
    Write-Host "  FAILED ($($g.Name)): $($_.Exception.Message)" -ForegroundColor Red
    Set-Status $g.Name $g.Id "failed" $_.Exception.Message
    return $false
  }
}

# ---------------------------------------------------------------- T99z82 gc2pc_gbaconv: Game Boy Advance games (the Game Boy Player's cartridges)
# A game in the GameCube Menu's Game Boy library (gc2pc\GBA\<game>\gba.json, added with Launcher Settings > Game Boy games) is converted
# ahead of time, like a GameCube game:
#   1. source\tools\gba\gba_discover runs it for a while in a convert-time interpreter, to find code that is only reached through
#      pointers or copied into RAM (convert time only; never part of the converted game);
#   2. source\tools\gba\gbarecomp.py translates the cartridge and the player's own GBA BIOS into C;
#   3. that C plus runtime\gba (the Game Boy Advance hardware model) is built into gba.dll in the game's folder.
# The Game Boy Player disc loads gba.dll when that cartridge is in the Player (runtime\hle\gbalib.c).  Nothing is interpreted at play time.
function Get-GbaBios {   # the GBA BIOS file: the GameCube Menu's choice (launcher.cfg gba_bios), else a 16 KB file in BIOS\GBA (then remembered)
  $cfg = Join-Path $root "launcher.cfg"
  if (Test-Path $cfg) { foreach ($l in [System.IO.File]::ReadAllLines($cfg)) { if ($l -like "gba_bios=*") { $p = $l.Substring(9).Trim(); if ($p -and (Test-Path -LiteralPath $p)) { return $p } } } }
  $d = Join-Path (Split-Path $root -Parent) "BIOS\GBA"
  $f = @(Get-ChildItem -LiteralPath $d -File -ErrorAction SilentlyContinue | Where-Object { $_.Length -eq 16384 } | Select-Object -First 1)
  if (-not $f.Count) { return $null }
  $lines = New-Object System.Collections.ArrayList
  if (Test-Path $cfg) { foreach ($l in [System.IO.File]::ReadAllLines($cfg)) { if ($l -notlike "gba_bios=*") { [void]$lines.Add($l) } } }
  [void]$lines.Add("gba_bios=$($f[0].FullName)")
  [System.IO.File]::WriteAllLines($cfg, [string[]]$lines.ToArray(), (New-Object System.Text.UTF8Encoding($false)))   # (the menu reads it as plain text)
  Write-Host "  Game Boy Advance BIOS: $($f[0].FullName) (remembered for the Game Boy Player)"
  return $f[0].FullName
}
function Get-GbBios($key, $sub, $size) {   # T99z85: the Game Boy Color (gbc_bios, BIOS\GBC, 2304 bytes) or Game Boy (gb_bios, BIOS\GB, 256) BIOS
  $cfg = Join-Path $root "launcher.cfg"
  if (Test-Path $cfg) { foreach ($l in [System.IO.File]::ReadAllLines($cfg)) { if ($l -like "$key=*") { $p = $l.Substring($key.Length + 1).Trim(); if ($p -and (Test-Path -LiteralPath $p)) { return $p } } } }
  $d = Join-Path (Split-Path $root -Parent) "BIOS\$sub"
  $f = @(Get-ChildItem -LiteralPath $d -File -ErrorAction SilentlyContinue | Where-Object { $_.Length -eq $size } | Select-Object -First 1)
  if ($f.Count) { return $f[0].FullName }
  return $null
}
function Native-Logged($exe, [string[]]$a, $logf) {   # run a program with its output (and errors) in a log file; returns its exit code
  # T99z84: the program's own name is quoted only when it has a space: Windows' py launcher misreads a quoted "py"
  # ("Unable to create process using '...\Python311\py"'), which stopped every Game Boy translation
  $ex = if ($exe -match ' ') { "`"$exe`"" } else { $exe }
  $line = (@($ex) + @($a | ForEach-Object { "`"$_`"" })) -join ' '
  cmd /c "$line > `"$logf`" 2>&1"
  return $LASTEXITCODE
}
function Cmake-Configure($src, $bld, [string[]]$extra, $what) {
  $cfgArgs = @("-S", $src, "-B", $bld, "-G", "Visual Studio 17 2022", "-A", "x64", "-T", "ClangCL", "--log-level=ERROR") + $extra
  $cmVer = [version](((& cmake --version | Select-Object -First 1) -replace '[^0-9.]', '').Trim('.'))
  if ($cmVer -ge [version]"4.4") { $cfgArgs += "-Wno-author" } else { $cfgArgs += "-Wno-dev" }
  & cmake @cfgArgs | Out-Host
  if ($LASTEXITCODE -ne 0) { throw "CMake configure failed ($what)" }
}
function Build-GbaTools {   # gba_discover.exe, built once (CMake builds it again only when its sources change)
  $tb = Join-Path $root "build\GBA\_tools"
  Cmake-Configure (Join-Path $root "source\tools\gba") $tb @() "Game Boy tools"
  $blog = Join-Path $tb "build.log"
  cmd /c "cmake --build `"$tb`" --config Release --target gba_discover > `"$blog`" 2>&1"
  if ($LASTEXITCODE -ne 0) {
    Get-Content $blog | Select-String -Pattern "error|fatal|LNK\d+" | Select-Object -First 30 | ForEach-Object { Write-Host "    $_" }
    throw "building gba_discover failed (full log: $blog)"
  }
  return (Join-Path $tb "Release\gba_discover.exe")
}
function Build-GbTools {   # T99z85: gb_discover.exe (Game Boy / Game Boy Color), built once like gba_discover.exe
  $tb = Join-Path $root "build\GBA\_gbtools"
  Cmake-Configure (Join-Path $root "source\tools\gb") $tb @() "Game Boy Color tools"
  $blog = Join-Path $tb "build.log"
  cmd /c "cmake --build `"$tb`" --config Release --target gb_discover > `"$blog`" 2>&1"
  if ($LASTEXITCODE -ne 0) {
    Get-Content $blog | Select-String -Pattern "error|fatal|LNK\d+" | Select-Object -First 30 | ForEach-Object { Write-Host "    $_" }
    throw "building gb_discover failed (full log: $blog)"
  }
  return (Join-Path $tb "Release\gb_discover.exe")
}
# T99z101 gc2pc_gbalearn: the places the game reached while playing that the last conversion had not found.  The Game Boy Player
# writes them to learned.txt in the game's folder (and says on the screen to convert the game again); they are translated with
# what discovery finds.  The file is copied next to the trace first: the translators take a comma-separated list of traces, and
# a game's folder name may hold a comma.
function Copy-Learned($c, $bk) {
  $src = Join-Path $c.Dir "learned.txt"
  if (-not (Test-Path -LiteralPath $src)) { return $null }
  $dst = Join-Path $bk "learned.txt"
  Copy-Item -LiteralPath $src -Destination $dst -Force
  $n = @(Get-Content -LiteralPath $dst | Where-Object { $_ -match '^[JLER] ' }).Count
  Write-Host "    + $n place(s) the game reached while playing (learned.txt)"
  return $dst
}
# T99z85 gc2pc_gbc: one Game Boy or Game Boy Color game.  Discovery runs the game from the Game Boy Color BIOS (as the Game Boy
# Player does) and, for an original Game Boy game, from the Game Boy BIOS too (the "Original green" choice); gbrecomp.py translates
# the code both found; the same gba.dll interface as a Game Boy Advance game.
function Convert-Gb($c, $j, $bk, $gen) {
  if (-not $script:gbcBios) { throw "no Game Boy Color BIOS file: put yours (2304 bytes) in BIOS\GBC, or choose it in the GameCube Menu: Launcher Settings > Game Boy games > Game Boy / Game Boy Color BIOS file" }
  if (-not $script:gbDiscover) { $script:gbDiscover = Build-GbTools }
  $bios = @($script:gbcBios); if ($j.system -eq "GB" -and $script:gbBios) { $bios += $script:gbBios }
  $traces = @()
  Write-Host "  1/3  discovery: the game runs for a while in the convert-time interpreter ($($bios.Count) BIOS)"
  for ($k = 0; $k -lt $bios.Count; $k++) {
    $trace = Join-Path $bk "trace$k.txt"; $traces += $trace
    $da = @($bios[$k], $j.rom); if ($j.save -and (Test-Path -LiteralPath $j.save)) { $da += $j.save }; $da += $trace
    $dlog = Join-Path $bk "discover$k.log"
    if ((Native-Logged $script:gbDiscover $da $dlog) -ne 0) { Get-Content $dlog -Tail 15 | ForEach-Object { Write-Host "    $_" }; throw "discovery failed (log: $dlog)" }
    Get-Content $dlog -Tail 1 | ForEach-Object { Write-Host "    $_" }
  }
  $lt = Copy-Learned $c $bk; if ($lt) { $traces += $lt }   # T99z101
  Write-Host "  2/3  translating the game into C"
  $tlog = Join-Path $bk "translate.log"
  if ((Native-Logged $py @("-I", (Join-Path $root "source\tools\gb\gbrecomp.py"), ($bios -join ','), $j.rom, ($traces -join ','), $gen) $tlog) -ne 0) {
    Get-Content $tlog -Tail 15 | ForEach-Object { Write-Host "    $_" }; throw "translation failed (log: $tlog)" }
  Get-Content $tlog -Tail 1 | ForEach-Object { Write-Host "    $_" }
  Write-Host "  3/3  building gba.dll"
  $bld = Join-Path $bk "vs"
  Cmake-Configure (Join-Path $root "source\tools\gb") $bld @("-DGB_GEN_DIR=$($gen -replace '\\', '/')") $c.Name
  return $bld
}
function Convert-Gba($c) {   # one Game Boy game; $true when its gba.dll was built
  Step "Game Boy game: $($c.Name)"
  try {
    $j = Get-Content -LiteralPath $c.Json -Raw | ConvertFrom-Json
    if (-not $j.rom -or -not (Test-Path -LiteralPath $j.rom)) { throw "its cartridge image is missing: $($j.rom)" }
    $gb = $j.system -eq "GB" -or $j.system -eq "GBC"   # T99z85
    $bk = Join-Path $root ("build\GBA\" + ($c.Name -replace '[^A-Za-z0-9]+', '_'))
    $gen = Join-Path $bk "gen"
    if (Test-Path -LiteralPath $gen) { Remove-Item -LiteralPath $gen -Recurse -Force }   # (files of an older conversion are not mixed in)
    New-Item -ItemType Directory -Force $gen | Out-Null
    if ($gb) { $bld = Convert-Gb $c $j $bk $gen } else {   # T99z85
    if (-not $script:gbaBios) { throw "no Game Boy Advance BIOS file. Choose yours in the GameCube Menu: Launcher Settings > Game Boy games > Game Boy Advance BIOS file (a 16 KB dump of your own Game Boy Advance)" }
    if (-not $script:gbaDiscover) { $script:gbaDiscover = Build-GbaTools }
    $trace = Join-Path $bk "trace.txt"
    Write-Host "  1/3  discovery: the game runs for a while in the convert-time interpreter (1-5 minutes)"
    $da = @($script:gbaBios, $j.rom); if ($j.save -and (Test-Path -LiteralPath $j.save)) { $da += $j.save }; $da += $trace
    $dlog = Join-Path $bk "discover.log"
    if ((Native-Logged $script:gbaDiscover $da $dlog) -ne 0) { Get-Content $dlog -Tail 15 | ForEach-Object { Write-Host "    $_" }; throw "discovery failed (log: $dlog)" }
    Get-Content $dlog -Tail 1 | ForEach-Object { Write-Host "    $_" }
    $tr = $trace; $lt = Copy-Learned $c $bk; if ($lt) { $tr = "$trace,$lt" }   # T99z101
    Write-Host "  2/3  translating the game into C"
    $tlog = Join-Path $bk "translate.log"
    if ((Native-Logged $py @("-I", (Join-Path $root "source\tools\gba\gbarecomp.py"), $script:gbaBios, $j.rom, $tr, $gen) $tlog) -ne 0) {
      Get-Content $tlog -Tail 15 | ForEach-Object { Write-Host "    $_" }; throw "translation failed (log: $tlog)" }
    Get-Content $tlog -Tail 1 | ForEach-Object { Write-Host "    $_" }
    Write-Host "  3/3  building gba.dll (big games take several minutes)"
    $bld = Join-Path $bk "vs"
    Cmake-Configure (Join-Path $root "source\tools\gba") $bld @("-DGBA_GEN_DIR=$($gen -replace '\\', '/')") $c.Name
    }
    $bt = [int]$script:cfg.build_threads; if ($bt -le 0) { $bt = [Math]::Max(2, [Environment]::ProcessorCount) }
    $mt = if ($script:cfg.parallel_compile) { " -- /p:UseMultiToolTask=true /p:EnforceProcessCountAcrossBuilds=true" } else { "" }
    $blog = Join-Path $bk "build.log"
    cmd /c "cmake --build `"$bld`" --config Release --target gba --parallel $bt$mt > `"$blog`" 2>&1"
    if ($LASTEXITCODE -ne 0) {
      Get-Content $blog | Select-String -Pattern "error|fatal|LNK\d+" | Select-Object -First 30 | ForEach-Object { Write-Host "    $_" }
      throw "build failed (full log: $blog)"
    }
    Copy-Item -LiteralPath (Join-Path $bld "Release\gba.dll") -Destination $c.Dir -Force   # (fails while the Game Boy Player is running with this game)
    $t = [System.IO.File]::ReadAllText($c.Json)
    $t = [regex]::Replace($t, '"converted"\s*:\s*(true|false)', '"converted": true')
    [System.IO.File]::WriteAllText($c.Json, $t, (New-Object System.Text.UTF8Encoding($false)))
    Write-Host "  ready: $($c.Name) (put it in the Game Boy Player: Games page > Game Boy Player disc > Y)" -ForegroundColor Green
    return $true
  } catch {
    Write-Host "  FAILED ($($c.Name)): $($_.Exception.Message)" -ForegroundColor Red
    return $false
  }
}

# A worker started by step 4 when convert.ini allows several games at once: converts the games in its list, then exits
if ($WorkerList) {
  try {
    $py = Find-Python; $cache = Join-Path $root ".cache"
    $ports = Join-Path $root "Ports"; New-Item -ItemType Directory -Force $ports | Out-Null
    $w = Get-Content $WorkerList -Raw | ConvertFrom-Json
    $script:cfg = Read-ConvertIni; $script:parallelNow = [int]$w.parallel
    $res = @()
    if ($w.counter) {
      # T149: one shared list; each worker takes the next game nobody has started yet (a named mutex guards the counter file),
      # so both workers stay busy to the end.  Before, each worker had a fixed half of the list: when one half held a game
      # that takes very long to compile (NBA Street V3: a 9 MB source file), the other worker finished early and the rest
      # of the list was converted one at a time.
      $all = @($w.games)
      $mtx = New-Object System.Threading.Mutex($false, "gc2pc_convert_queue")
      while ($true) {
        $i = -1
        [void]$mtx.WaitOne()
        try { $i = [int]((Get-Content $w.counter -Raw).Trim()); Set-Content $w.counter ($i + 1) } finally { $mtx.ReleaseMutex() }
        if ($i -lt 0 -or $i -ge $all.Count) { break }
        $g = $all[$i]
        $r = @(Convert-Game $g); $res += [pscustomobject]@{ name = [string]$g.Name; ok = ($r.Count -gt 0 -and $r[-1] -eq $true) }
        ConvertTo-Json -InputObject @($res) | Set-Content ($WorkerList + ".result")   # kept current, so a stopped worker's finished games still count
      }
    } else {
      foreach ($g in @($w.games)) { $r = @(Convert-Game $g); $res += [pscustomobject]@{ name = [string]$g.Name; ok = ($r.Count -gt 0 -and $r[-1] -eq $true) } }
    }
    ConvertTo-Json -InputObject @($res) | Set-Content ($WorkerList + ".result")
  } catch { Write-Host "worker $WorkerId stopped: $($_.Exception.Message)" -ForegroundColor Red }
  Stop-Transcript | Out-Null
  exit 0
}

try {
  Write-Host "gc2pc - GameCube to PC" -ForegroundColor Yellow
  if (-not [Environment]::Is64BitOperatingSystem) { throw "A 64-bit version of Windows is required." }

  # ---------------------------------------------------------------- 1. games
  Step "1/4  Games to convert"
  $explicit = $true
  if ($Queue) { $qf = Join-Path $root "queue.txt"; if (Test-Path $qf) { $Games = @(Get-Content $qf | Where-Object { $_.Trim() }) } }
  $todo = @()
  # T99z58: the GameCube Menu: the user's own BIOS file becomes a disc folder (step 3, tools\bios.py) converted like a game
  $script:menuBuild = [bool]$Menu
  if ($Menu) {
    $Menu = $Menu.Trim('"'); if (-not (Test-Path $Menu -PathType Leaf)) { throw "BIOS file not found: $Menu" }
    $md = Join-Path $root "build\GameCube Menu disc"
    $todo += [pscustomobject]@{ Path = $md; Dir = $md; Id = "GIPL01"; Title = "GameCube Menu"; Name = "GameCube Menu"; Disc = 0; Menu = $true }
    Write-Host "  GameCube Menu from $Menu"
    $Games = @()
  }
  foreach ($g in $Games) {
    $g = $g.Trim('"'); if (-not (Test-Path $g)) { Write-Host "  missing: $g"; continue }
    $info = Read-Id $g
    if (-not $info -or $info.Id -notmatch '^[A-Z0-9]{6}$') { Write-Host "  not a GameCube game: $g"; continue }
    $name = if (Test-Path $g -PathType Container) { Split-Path $g -Leaf } else { [System.IO.Path]::GetFileNameWithoutExtension($g) }
    # T99z80 gc2pc_isoname: Windows folders cannot end in a space or a dot; "Spider-Man 2 .iso" gave the name "Spider-Man 2 ", and
    # extracting into Roms\GC\"Spider-Man 2 " failed (the whole queue stopped there)
    $name = $name.TrimEnd(' ', '.')
    $todo += [pscustomobject]@{ Path = $g; Dir = $g; Id = $info.Id; Title = $info.Title; Name = $name; Disc = $info.Disc }
    Set-Status $name $info.Id "queued" "waiting to be converted"
    Write-Host "  $($info.Id)  $name"
  }
  $gbaTodo = @()
  if ($GbaQueue) {   # T99z82: Game Boy games from the GameCube Menu (gba_queue.txt: one gc2pc\GBA\<game> folder per line)
    $gq = Join-Path $root "gba_queue.txt"
    $lines = @(); if (Test-Path $gq) { $lines = @(Get-Content $gq | Where-Object { $_.Trim() }) }
    foreach ($d in $lines) {
      $d = $d.Trim().Trim('"'); $jp = Join-Path $d "gba.json"
      if (-not (Test-Path -LiteralPath $jp)) { Write-Host "  not in the Game Boy library: $d"; continue }
      $gbaTodo += [pscustomobject]@{ Dir = $d; Json = $jp; Name = (Split-Path $d -Leaf) }
      Write-Host "  Game Boy  $(Split-Path $d -Leaf)"
    }
    if (-not $gbaTodo.Count) { throw "No Game Boy games to convert. Choose them in the GameCube Menu: Launcher Settings > Game Boy games > Convert Game Boy games." }
  }
  if ($todo.Count -eq 0 -and -not $Menu -and -not $GbaQueue) { throw "No GameCube games to convert. Add an extracted disc folder or a .iso/.gcm from the launcher." }
  # alphabetical order of the folder/file name (T79: the order does not matter, no game is needed by another)
  $todo = @($todo | Sort-Object @{ Expression = { $_.Name } })

  # ---------------------------------------------------------------- 2. tools
  Step "2/4  Build tools"
  $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
  Refresh-Path
  $py = Find-Python; $needGit = -not (Have git); $needCmake = -not (Have cmake); $vs = Find-VS
  if (-not $py -or $needGit -or $needCmake -or -not $vs) {
    if (-not $isAdmin) {
      # installing tools needs administrator rights once: hand the same job to an elevated copy of this script
      if (-not $GbaQueue) { $qf = Join-Path $root "queue.txt"; Set-Content $qf ($todo | ForEach-Object { $_.Path }) }   # T99z82: -GbaQueue keeps gba_queue.txt
      Write-Host "Some build tools are missing; asking Windows for administrator permission to install them..."
      Stop-Transcript | Out-Null
      $again = if ($Menu) { @("-Menu", "`"$Menu`"") } elseif ($GbaQueue) { @("-GbaQueue") } else { @("-Queue") }   # T99z58; T99z82
      Start-Process powershell -Verb RunAs -ArgumentList (@("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"") + $again)
      exit 0
    }
    if (-not (Have winget)) { throw "winget (App Installer) was not found. Install Python 3.9+, Git, CMake and Visual Studio 2022 Build Tools (C++ + Clang) manually, then try again." }
    $common = @("--accept-package-agreements", "--accept-source-agreements", "--silent", "--disable-interactivity")
    if (-not $py)      { Write-Host "Installing Python..."; winget install -e --id Python.Python.3.12 @common }
    if ($needGit)      { Write-Host "Installing Git..."; winget install -e --id Git.Git @common }
    if ($needCmake)    { Write-Host "Installing CMake..."; winget install -e --id Kitware.CMake @common }
    if (-not $vs) {
      $comps = @("Microsoft.VisualStudio.Workload.VCTools", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "Microsoft.VisualStudio.Component.VC.Llvm.Clang", "Microsoft.VisualStudio.Component.VC.Llvm.ClangToolset", "Microsoft.VisualStudio.Component.Windows11SDK.22621")
      $addArgs = ($comps | ForEach-Object { "--add $_" }) -join " "
      $vsInst = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer"
      $vw = Join-Path $vsInst "vswhere.exe"; $existing = $null
      if (Test-Path $vw) { $existing = & $vw -latest -products * -version "[17.0,18.0)" -property installationPath 2>$null | Select-Object -First 1 }
      if ($existing) {
        $p = Start-Process -FilePath (Join-Path $vsInst "setup.exe") -Wait -PassThru -ArgumentList "modify --installPath `"$existing`" $addArgs --includeRecommended --passive --norestart --force"
        if ($p.ExitCode -notin 0, 3010) { throw "Visual Studio Installer exited with code $($p.ExitCode). Open 'Visual Studio Installer' > Modify, tick 'Desktop development with C++' and 'C++ Clang tools for Windows', then try again." }
      } else {
        winget install -e --id Microsoft.VisualStudio.2022.BuildTools @common --override "--quiet --wait --norestart $addArgs --includeRecommended"
      }
    }
    Refresh-Path
    foreach ($p in @("$env:ProgramFiles\CMake\bin", "$env:ProgramFiles\Git\cmd")) { if (Test-Path $p) { $env:Path += ";$p" } }
    $py = Find-Python; $vs = Find-VS
  }
  if (-not $py) { throw "Python 3.9+ is still not available. Restart your PC and try again." }
  if (-not (Have git) -or -not (Have cmake)) { throw "Git or CMake is not available yet. Restart your PC and try again." }
  if (-not $vs) { throw "Visual Studio Build Tools with the C++ Clang component was not found. Open 'Visual Studio Installer' > Modify > tick 'C++ Clang tools for Windows'." }
  Write-Host "Tools OK."

  # ---------------------------------------------------------------- 3. symbol sources + disc images
  Step "3/4  Symbol tables and disc images"
  $cache = Join-Path $root ".cache"; New-Item -ItemType Directory -Force $cache | Out-Null
  if ($Menu) {   # T99z58: the BIOS's menu program, unscrambled and written as a disc folder (nothing from it leaves this PC)
    $md = Join-Path $root "build\GameCube Menu disc"
    & $py -I (Join-Path $root "source\tools\bios.py") $Menu $md
    if ($LASTEXITCODE -ne 0) { throw "That file is not a GameCube BIOS that gc2pc can use (see above)." }
  }
  # A public decomp project may publish the exact function names of a disc being converted now.  Fetch just its config folder
  # (a few MB); the translator uses it only when its recorded checksum matches that disc exactly.  Optional: without it (no
  # internet) the game is named by signatures and the built-in reference profile like every other game.
  New-Item -ItemType Directory -Force (Join-Path $cache "decomps") | Out-Null
  foreach ($id in @($todo | ForEach-Object { [string]$_.Id } | Select-Object -Unique)) {
    $dst = Get-DecompDir $id; if (-not $dst) { continue }
    if (Test-Path (Join-Path $dst "config")) { continue }
    $url = $DECOMPS[$id]
    Write-Host "Fetching exact symbols for $id ($url, config folder only)..."
    try {
      git clone --quiet --depth 1 --filter=blob:none --sparse $url $dst 2>$null
      if ($LASTEXITCODE -eq 0) { git -C $dst sparse-checkout set config 2>$null }
      if ($LASTEXITCODE -ne 0) { Write-Host "  (could not fetch - continuing without it)"; Remove-Item -Recurse -Force $dst -ErrorAction SilentlyContinue }
    } catch { Write-Host "  (could not fetch - continuing without it)" }
  }
  $script:extractFailed = @()
  foreach ($g in $todo) {   # disc images are extracted next to the other games, once
    if (Test-Path $g.Path -PathType Leaf) {
      # T99z80 gc2pc_isohome: an image whose own folder is already the extracted copy of the same disc (same game ID and disc number)
      # uses that folder; nothing is extracted again.  GC2PC_NO_ISOHOME=1: always extract into Roms\GC\<name>, as before.
      $here = Split-Path $g.Path -Parent
      if (-not $env:GC2PC_NO_ISOHOME -and (Test-Path -LiteralPath (Join-Path $here "sys\main.dol"))) {
        $hi = Read-Id $here
        if ($hi -and $hi.Id -eq $g.Id -and $hi.Disc -eq $g.Disc) { Write-Host "Using the extracted copy of $($g.Name) in $here"; $g.Dir = $here; continue }
      }
      $dst = Join-Path $romDir $g.Name
      if (-not (Test-Path (Join-Path $dst "sys\main.dol"))) {
        Write-Host "Extracting $($g.Path) ..."
        New-Item -ItemType Directory -Force $dst | Out-Null
        & $py -I (Join-Path $root "source\tools\gcm_extract.py") $g.Path $dst
        if ($LASTEXITCODE -ne 0) {
          # T99z80: one unreadable image no longer stops the whole queue: that game is marked failed and the others go on
          Set-Status $g.Name $g.Id "failed" "could not read the disc image"
          Write-Host "Could not read $($g.Path) (only raw .iso/.gcm; convert .rvz/.ciso/.gcz to ISO in Dolphin first): $($g.Name) is skipped" -ForegroundColor Red
          $script:extractFailed += $g.Name; continue
        }
      }
      $g.Dir = $dst
    }
  }
  if ($script:extractFailed.Count) { $todo = @($todo | Where-Object { $script:extractFailed -notcontains $_.Name }) }

  # ---------------------------------------------------------------- 4. translate + build each game
  if ($GbaQueue) {   # T99z82: the Game Boy games, one after another (each build uses all the processor's threads)
    $script:cfg = Read-ConvertIni; $script:parallelNow = 1
    # T99z85: each BIOS is needed only when a game of its system is in the list (an error for that game only); the discovery
    # programs are built when the first game that needs one comes
    $script:gbaBios = Get-GbaBios
    $script:gbcBios = Get-GbBios "gbc_bios" "GBC" 2304; $script:gbBios = Get-GbBios "gb_bios" "GB" 256
    $script:gbaDiscover = $null; $script:gbDiscover = $null
    Step "4/4  Game Boy games"
    $built = @(); $failed = @()
    foreach ($c in $gbaTodo) { $r = @(Convert-Gba $c); if ($r.Count -and $r[-1] -eq $true) { $built += $c.Name } else { $failed += $c.Name } }
    Remove-Item (Join-Path $root "gba_queue.txt") -Force -ErrorAction SilentlyContinue
    Write-Host ""
    if ($built.Count) { Write-Host ("Converted: " + ($built -join ", ")) -ForegroundColor Green }
    if ($failed.Count) { Write-Host ("Failed: " + ($failed -join ", ") + "   (see installer.log)") -ForegroundColor Red }
    Write-Host "Play: GameCube Menu > Games > the Game Boy Player disc > Y > choose the game."
  } else {
  try { Update-DlssPack } catch { Write-Host "DLSS pack not made: $($_.Exception.Message)" -ForegroundColor Yellow }   # T99z49 (before the workers start)
  $ports = Join-Path $root "Ports"; New-Item -ItemType Directory -Force $ports | Out-Null
  $built = @(); $failed = @($script:extractFailed)   # T99z80: images that could not be read
  $script:cfg = Read-ConvertIni
  $n = [Math]::Min([int]$script:cfg.parallel_games, $todo.Count)
  if ($n -le 1) {
    $script:parallelNow = 1
    foreach ($g in $todo) { $r = @(Convert-Game $g); if ($r.Count -and $r[-1] -eq $true) { $built += $g.Name } else { $failed += $g.Name } }
  } else {
    # convert.ini parallel_games: several copies of this script ("workers") convert their share of the games at the same time
    Step "4/4  converting $($todo.Count) games, $n at a time (convert.ini: parallel_games)"
    $wdir = Join-Path $root "build\_workers"; New-Item -ItemType Directory -Force $wdir | Out-Null
    Get-ChildItem $wdir -File -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
    $procs = @(); $lists = @(); $script:workerLogs = @()
    $counter = Join-Path $wdir "next_game.txt"; Set-Content $counter "0"   # T149: the workers take games from one shared list
    for ($k = 0; $k -lt $n; $k++) {
      $lf = Join-Path $wdir "worker_$k.json"; $lists += $lf; $script:workerLogs += (Join-Path $root "installer_w$k.log")
      @{ parallel = $n; games = @($todo); counter = $counter } | ConvertTo-Json -Depth 5 | Set-Content $lf
      $procs += Start-Process powershell -NoNewWindow -PassThru -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"", "-WorkerList", "`"$lf`"", "-WorkerId", "$k")
    }
    foreach ($p in $procs) { $p.WaitForExit() }
    foreach ($lf in $lists) {
      $rf = "$lf.result"
      if (Test-Path $rf) { $arr = Get-Content $rf -Raw | ConvertFrom-Json; foreach ($r in $arr) { if ($r.ok) { $built += [string]$r.name } else { $failed += [string]$r.name } } }
    }
    foreach ($g in $todo) { if ($built -notcontains $g.Name -and $failed -notcontains $g.Name) { $failed += $g.Name; Set-Status $g.Name $g.Id "failed" "the conversion worker stopped (see installer_w*.log)" } }
  }
  if ($Queue) { Remove-Item (Join-Path $root "queue.txt") -Force -ErrorAction SilentlyContinue }
  Write-Host ""
  if ($built.Count) { Write-Host ("Built: " + ($built -join ", ")) -ForegroundColor Green }
  if ($failed.Count) { Write-Host ("Failed: " + ($failed -join ", ") + "   (see installer.log)") -ForegroundColor Red }
  if ($Menu) { Write-Host "Start it with: Play - GameCube Menu.bat (in the gc2pc folder)." }   # T99z59
  else { Write-Host "Play from the gc2pc launcher. In game: F1 (or L1 on a controller) opens the settings menu." }
  }   # T99z82 (end of the GameCube games' step 4)
} catch {
  Write-Host ""
  Write-Host "CONVERSION FAILED: $($_.Exception.Message)" -ForegroundColor Red
  Write-Host "A full log is in: $log"
}
Stop-Transcript | Out-Null
# the workers' logs go into installer.log too (the launcher's "Conversion log" opens that one)
foreach ($wl in @($script:workerLogs)) {
  if (-not $wl -or -not (Test-Path $wl)) { continue }
  Add-Content $log ""; Add-Content $log "===== $(Split-Path $wl -Leaf) ====="; Get-Content $wl | Add-Content $log
}
if ($Queue -or $Menu -or $GbaQueue) { Write-Host ""; Read-Host "Press Enter to close this window" | Out-Null }   # T99z59: -Menu too (its window closed at once, like a crash)
