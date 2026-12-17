<#
 gc2pc GameCube Menu tools (T99z58): the actions of the GameCube Menu's "Launcher Settings" page (X on the menu) and of its
 "Insert a different memory card" page (Y on the Memory Card screen).  Started by the menu as
   powershell -File GameCube_Menu_tools.ps1 -Action <name>
 with the gc2pc folder as the working folder.  "Make GameCube Menu.bat" runs the action MakeMenu.

   Convert        choose games in Roms\GC and convert them (Installer.ps1 -Queue, as the gc2pc launcher does)
   AddFolder      convert an extracted disc folder (with sys and files), or (T99z71) the games found in a folder and, with
                  "Look in subfolders" ticked, all its subfolders (a .iso / .gcm is preferred over an extracted copy of the
                  same game); a list to tick the games to convert
   AddImage       convert a .iso / .gcm disc image
   Universal      the in-game F1 menu's settings for every game (the same window as the gc2pc launcher's)
   TexturePacks   open the TexturePacks folder
   DownloadArt    save each converted game's art by its game ID from GameTDB (the database Dolphin takes its covers from):
                  the front of the box, the 3D box and the disc (Ports\<game>\art\cover2d.png, cover3d.png, disc.png);
                  Wikipedia's box art when GameTDB has no front cover.  Pictures already there are kept.  (T99z62)
   CardImage      put a memory card image (.raw / .gcp) into slot B
   CardFolder     put a folder of .gci saves into slot B
   MakeMenu       make the GameCube Menu from your own GameCube BIOS file (Installer.ps1 -Menu)
   GbaImport      T99z70: add the Game Boy Advance games (.gba) in a folder to the menu's Game Boy library (gc2pc\GBA\<game>\gba.json),
                  then get their box art.  The ROMs stay where they are; a .sav next to a ROM is its save.
                  T99z85: Game Boy (.gb, .sgb) and Game Boy Color (.gbc) games too (gba.json "system": GBA, GBC or GB)
   GbaBios        T99z70: choose your Game Boy Advance BIOS file (16 KB) for the Game Boy Player
   GbBios         T99z85: choose your Game Boy Color BIOS (2304 bytes, launcher.cfg gbc_bios=) or Game Boy BIOS (256 bytes, gb_bios=)
   DownloadArtAll T99z83: DownloadArt, then GbaArt (the Games list's UI options, Z > Download game art)
   GbaArt         T99z70: box art for the Game Boy games: the front of the box from libretro's thumbnail collection, found by
                  the ROM's checksum or game code in the No-Intro list (libretro-database)
   GbaArtFolder   T99z70: add pictures from a folder you downloaded (3D boxes, cartridges, box fronts): matched to the games by name
   GbaConvert     T99z71; T99z82: choose Game Boy games in the library and convert them (Installer.ps1 -GbaQueue: gba.dll in each game's folder)
   RomFolderGC, RomFolderGBA, RomFolderGBC, RomFolderGB
                  T99z88 gc2pc_romfolders: Launcher Settings > ROM folders: choose the folder of one system's games (launcher.cfg rom_gc=,
                  rom_gba=, rom_gbc=, rom_gb=; not chosen: Roms\GC, Roms\GBA, Roms\GBC, Roms\GB next to gc2pc).  GameCube: the folder
                  "Convert games..." lists.  Game Boy systems: the games in that folder are added to the Game Boy library at once.
#>
param([string]$Action = "")
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
[System.Windows.Forms.Application]::EnableVisualStyles()

$root = $PSScriptRoot
$ports = Join-Path $root "Ports"
$menuDir = $root   # T99z59: the GameCube Menu (and its launcher.cfg) is in the gc2pc folder itself
$romDir = Join-Path (Split-Path $root -Parent) "Roms\GC"
# T99z88 gc2pc_romfolders: each system's games folder can be chosen in the menu (launcher.cfg rom_gc= / rom_gba= / rom_gbc= / rom_gb=)
$script:romSys = [ordered]@{ gc = @("GC", "GameCube"); gba = @("GBA", "Game Boy Advance"); gbc = @("GBC", "Game Boy Color"); gb = @("GB", "Game Boy") }
function Get-MenuCfg($key) {
  $cfg = Join-Path $menuDir "launcher.cfg"; if (-not (Test-Path -LiteralPath $cfg)) { return "" }
  foreach ($l in [System.IO.File]::ReadAllLines($cfg)) { if ($l.StartsWith("$key=")) { return $l.Substring($key.Length + 1).Trim() } }
  return ""
}
function Get-RomDir($sys) {   # the folder chosen for that system, else Roms\<GC|GBA|GBC|GB> next to gc2pc
  $def = Join-Path (Split-Path $root -Parent) ("Roms\" + $script:romSys[$sys][0])
  if ($env:GC2PC_NO_ROMFOLDERS -eq "1") { return $def }
  $p = Get-MenuCfg "rom_$sys"
  if ($p -and (Test-Path -LiteralPath $p -PathType Container)) { return $p }
  return $def
}
$romDir = Get-RomDir "gc"
$statusDir = Join-Path $root "status"
$gbaDir = Join-Path $root "GBA"                                         # T99z70: the Game Boy library (one folder per game)
$gbaRomDir = Get-RomDir "gba"   # T99z88

function Load-Json($p) { try { return Get-Content $p -Raw -ErrorAction Stop | ConvertFrom-Json } catch { return $null } }
function Say($text, $title) { [System.Windows.Forms.MessageBox]::Show($text, $(if ($title) { $title } else { "GameCube Menu" })) | Out-Null }
function Read-Id($path) {   # game ID from an extracted folder (sys\boot.bin) or a disc image
  $f = if (Test-Path $path -PathType Container) { Join-Path $path "sys\boot.bin" } else { $path }
  if (-not (Test-Path $f)) { return $null }
  $s = [System.IO.File]::OpenRead($f); $b = New-Object byte[] 0x20; [void]$s.Read($b, 0, 0x20); $s.Close()
  $id = [System.Text.Encoding]::ASCII.GetString($b, 0, 6)
  # T99z78 gc2pc_gcmagic: the GameCube disc mark (bytes 1C-1F = C2 33 9F 3D) is compared byte by byte.  PowerShell reads the literal
  # 0xC2339F3D as the negative Int32 -1036804291, and the [uint32] value built from the bytes never equalled it, so every disc was
  # "not a GameCube game": Convert games and Add game folder found nothing, Add disc image refused every image.
  $isGC = ($b[0x1c] -eq 0xC2) -and ($b[0x1d] -eq 0x33) -and ($b[0x1e] -eq 0x9F) -and ($b[0x1f] -eq 0x3D)
  return [pscustomobject]@{ Id = $id; IsGC = $isGC; Disc = [int]$b[6] }   # T99z71: Disc = disc number (0 = first)
}

# ------------------------------------------------------------------ conversion (the same queue the gc2pc launcher uses)
function Start-Conversion([string[]]$paths) {
  if (-not $paths.Count) { return }
  $busy = @(Get-CimInstance Win32_Process -Filter "Name='powershell.exe'" -ErrorAction SilentlyContinue | Where-Object { $_.CommandLine -like "*Installer.ps1*" })
  if ($busy.Count) { Say "A conversion is already running. Wait for it to finish, then add the next games."; return }
  Set-Content (Join-Path $root "queue.txt") $paths
  New-Item -ItemType Directory -Force $statusDir | Out-Null
  foreach ($p in $paths) {
    $i = Read-Id $p; $n = if (Test-Path $p -PathType Container) { Split-Path $p -Leaf } else { [System.IO.Path]::GetFileNameWithoutExtension($p) }
    $n = $n.TrimEnd(' ', '.')   # T99z80: the name Installer.ps1 gives the game (a folder name cannot end in a space or a dot)
    @{ name = $n; id = $i.Id; state = "queued"; message = "waiting"; time = (Get-Date).ToString("yyyy-MM-dd HH:mm") } | ConvertTo-Json | Set-Content (Join-Path $statusDir "$n.json")
  }
  Start-Process powershell -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$(Join-Path $root 'Installer.ps1')`"", "-Queue") | Out-Null
  Say ("Converting $($paths.Count) game(s). A console window shows the progress; each game appears in the Games menu when it is done.")
}
# T99z71: the GameCube games in a folder: its .iso / .gcm files and extracted discs (a folder with sys\boot.bin), and with $sub
# those in every subfolder too (not inside an extracted disc).  The same game (ID) found as an image and as an extracted copy is
# taken from the image (the same disc twice: the first found).  A game's name is its folder's name when the folder holds just that game, else the image's file name.
function Find-GamesIn($dir, [bool]$sub) {
  $all = New-Object System.Collections.ArrayList
  function Walk($d, $depth) {
    $isos = @(Get-ChildItem -LiteralPath $d -File -ErrorAction SilentlyContinue | Where-Object { $_.Extension -in ".iso", ".gcm" })
    $leaf = Split-Path $d -Leaf; $alone = ($d -ne $dir) -and $isos.Count -eq 1
    foreach ($f in $isos) {
      $i = Read-Id $f.FullName; if (-not $i -or -not $i.IsGC) { continue }
      $n = $(if ($alone) { $leaf } else { [System.IO.Path]::GetFileNameWithoutExtension($f.Name).TrimEnd(' ', '.') })   # T99z80: as Installer.ps1 names it
      [void]$all.Add([pscustomobject]@{ Name = $n; Path = $f.FullName; Id = $i.Id; Disc = $i.Disc; Iso = $true })
    }
    if (Test-Path -LiteralPath (Join-Path $d "sys\boot.bin")) {
      $i = Read-Id $d; if ($i -and $i.IsGC) { [void]$all.Add([pscustomobject]@{ Name = $leaf; Path = $d; Id = $i.Id; Disc = $i.Disc; Iso = $false }) }
      return   # an extracted disc: nothing more inside it
    }
    if ($depth -le 0) { return }
    foreach ($s in Get-ChildItem -LiteralPath $d -Directory -ErrorAction SilentlyContinue) { Walk $s.FullName ($depth - 1) }
  }
  Walk $dir $(if ($sub) { 6 } else { 0 })
  $found = @(); $seen = @{}
  foreach ($g in @($all | Sort-Object { -not $_.Iso })) {   # images first: an image wins over another copy of the same disc
    $key = "$($g.Id)/$($g.Disc)"   # game ID + disc number (Disc 1 and Disc 2 share the ID)
    if ($seen.ContainsKey($key)) { continue }
    $seen[$key] = $true
    $found += [pscustomobject]@{ Name = $g.Name; Path = $g.Path; Id = $g.Id; Done = (Test-Path -LiteralPath (Join-Path $ports "$($g.Name)\port.json")) }
  }
  return @($found | Sort-Object Name)
}
function Find-Games {   # the Roms\GC folder and its subfolders (T99z71: images preferred)
  if (-not (Test-Path $romDir)) { return @() }
  return Find-GamesIn $romDir $true
}
# T99z71: choose a folder, with "Look in subfolders" (ticked unless $subDefault is $false); returns @{ Path; Sub } or $null
function Pick-SourceFolder($title, $start, $subDefault = $true) {
  $f = New-Object System.Windows.Forms.Form; Dark $f; $f.Text = $title; $f.Size = New-Object System.Drawing.Size(640, 190); $f.StartPosition = "CenterScreen"; $f.TopMost = $true
  $f.FormBorderStyle = "FixedDialog"; $f.MaximizeBox = $false
  $tb = New-Object System.Windows.Forms.TextBox; $tb.Location = New-Object System.Drawing.Point(12, 16); $tb.Width = 490; $tb.Text = $start
  $tb.BackColor = [System.Drawing.Color]::FromArgb(34, 34, 40); $tb.ForeColor = [System.Drawing.Color]::White; $f.Controls.Add($tb)
  $br = New-Object System.Windows.Forms.Button; $br.Text = "Browse..."; $br.Location = New-Object System.Drawing.Point(512, 14); $br.Width = 100; $br.FlatStyle = "Flat"; $f.Controls.Add($br)
  $br.Add_Click({ $d = New-Object System.Windows.Forms.FolderBrowserDialog; $d.ShowNewFolderButton = $false; if (Test-Path $tb.Text) { $d.SelectedPath = $tb.Text }; if ($d.ShowDialog($f) -eq "OK") { $tb.Text = $d.SelectedPath } })
  $cb = New-Object System.Windows.Forms.CheckBox; $cb.Text = "Look in subfolders"; $cb.Checked = [bool]$subDefault; $cb.AutoSize = $true; $cb.Location = New-Object System.Drawing.Point(12, 52); $f.Controls.Add($cb)
  $script:pickOk = $false
  $ok = New-Object System.Windows.Forms.Button; $ok.Text = "Find games"; $ok.Location = New-Object System.Drawing.Point(352, 100); $ok.Size = New-Object System.Drawing.Size(130, 32); $ok.FlatStyle = "Flat"
  $ok.BackColor = [System.Drawing.Color]::FromArgb(88, 101, 242); $ok.Add_Click({ $script:pickOk = $true; $f.Close() }); $f.Controls.Add($ok); $f.AcceptButton = $ok
  $no = New-Object System.Windows.Forms.Button; $no.Text = "Cancel"; $no.Location = New-Object System.Drawing.Point(492, 100); $no.Size = New-Object System.Drawing.Size(120, 32); $no.FlatStyle = "Flat"
  $no.Add_Click({ $f.Close() }); $f.Controls.Add($no)
  [void]$f.ShowDialog()
  if (-not $script:pickOk -or -not $tb.Text -or -not (Test-Path -LiteralPath $tb.Text -PathType Container)) { return $null }
  return [pscustomobject]@{ Path = $tb.Text; Sub = $cb.Checked }
}
function Dark($c) { $c.BackColor = [System.Drawing.Color]::FromArgb(28, 28, 34); $c.ForeColor = [System.Drawing.Color]::White; $c.Font = New-Object System.Drawing.Font("Segoe UI", 10) }
function Show-Choose {
  $games = @(Find-Games)
  if (-not $games.Count) { Say "No games found in $romDir.`n`nPut each game there as an extracted disc folder (with 'sys' and 'files') or a .iso file, or use 'Add game folder...'."; return }
  Show-ChooseList $games $romDir   # T99z88: the chosen GameCube games folder
}
function Show-ChooseList($games, $where, [scriptblock]$onOk = $null) {   # T99z71: the tick list, for any set of found games (T99z82: $onOk gets the ticked paths)
  $dlg = New-Object System.Windows.Forms.Form; Dark $dlg
  $dlg.Text = "Choose games to convert"; $dlg.Size = New-Object System.Drawing.Size(680, 600); $dlg.StartPosition = "CenterScreen"; $dlg.TopMost = $true
  $lbl = New-Object System.Windows.Forms.Label; $lbl.Text = "Tick the games to convert ($($games.Count) found in $where). Converted games are marked."
  $lbl.AutoSize = $true; $lbl.Location = New-Object System.Drawing.Point(12, 10); $dlg.Controls.Add($lbl)
  $cl = New-Object System.Windows.Forms.CheckedListBox; $cl.CheckOnClick = $true; $cl.Location = New-Object System.Drawing.Point(12, 36); $cl.Size = New-Object System.Drawing.Size(580, 440); $cl.Anchor = "Top,Bottom,Left,Right"
  $cl.BackColor = [System.Drawing.Color]::FromArgb(34, 34, 40); $cl.ForeColor = [System.Drawing.Color]::White; $cl.BorderStyle = "None"
  foreach ($g in $games) { [void]$cl.Items.Add(("{0}   [{1}]{2}" -f $g.Name, $g.Id, $(if ($g.Done) { "   - converted" } else { "" }))) }
  $dlg.Controls.Add($cl)
  $row = New-Object System.Windows.Forms.FlowLayoutPanel; $row.Dock = "Bottom"; $row.Height = 48; $row.Padding = New-Object System.Windows.Forms.Padding(8, 6, 8, 6); $dlg.Controls.Add($row)
  $script:chooseOk = $false
  # T99z79: "Tick all" ticks every game in the list (then reads "Untick all", which clears every tick)
  foreach ($t in @("Convert ticked", "Tick all", "Tick new games", "Cancel")) {
    $b = New-Object System.Windows.Forms.Button; $b.Text = $t; $b.Width = 150; $b.Height = 32; $b.FlatStyle = "Flat"; $b.FlatAppearance.BorderSize = 0
    $b.BackColor = [System.Drawing.Color]::FromArgb(52, 52, 60); $row.Controls.Add($b)
    if ($t -eq "Convert ticked") { $b.BackColor = [System.Drawing.Color]::FromArgb(88, 101, 242); $b.Add_Click({ $script:chooseOk = $true; $dlg.Close() }) }
    elseif ($t -eq "Tick all") { $b.Add_Click({ $on = $this.Text -eq "Tick all"; for ($k = 0; $k -lt $games.Count; $k++) { $cl.SetItemChecked($k, $on) }; $this.Text = $(if ($on) { "Untick all" } else { "Tick all" }) }) }
    elseif ($t -eq "Tick new games") { $b.Add_Click({ for ($k = 0; $k -lt $games.Count; $k++) { $cl.SetItemChecked($k, -not $games[$k].Done) } }) }
    else { $b.Add_Click({ $dlg.Close() }) }
  }
  [void]$dlg.ShowDialog()
  if (-not $script:chooseOk) { return }
  $paths = @(); foreach ($k in $cl.CheckedIndices) { $paths += $games[$k].Path }
  if ($onOk) { & $onOk $paths } else { Start-Conversion $paths }
}
function Pick-Folder($what) {
  $dlg = New-Object System.Windows.Forms.FolderBrowserDialog; $dlg.Description = $what; $dlg.ShowNewFolderButton = $false
  if (Test-Path $romDir) { $dlg.SelectedPath = $romDir }
  $owner = New-Object System.Windows.Forms.Form; $owner.TopMost = $true
  if ($dlg.ShowDialog($owner) -ne "OK") { return $null }
  return $dlg.SelectedPath
}
function Pick-File($title, $filter, $dir) {
  $dlg = New-Object System.Windows.Forms.OpenFileDialog; $dlg.Title = $title; $dlg.Filter = $filter
  if ($dir -and (Test-Path $dir)) { $dlg.InitialDirectory = $dir }
  $owner = New-Object System.Windows.Forms.Form; $owner.TopMost = $true
  if ($dlg.ShowDialog($owner) -ne "OK") { return $null }
  return $dlg.FileName
}

# ------------------------------------------------------------------ memory card in slot B (the menu's launcher.cfg)
function Set-MenuCfg($key, $value) {
  $cfg = Join-Path $menuDir "launcher.cfg"; $lines = New-Object System.Collections.ArrayList; $done = $false
  if (Test-Path $cfg) { foreach ($l in [System.IO.File]::ReadAllLines($cfg)) { if ($l -like "$key=*") { [void]$lines.Add("$key=$value"); $done = $true } else { [void]$lines.Add($l) } } }
  if (-not $done) { [void]$lines.Add("$key=$value") }
  New-Item -ItemType Directory -Force $menuDir | Out-Null
  [System.IO.File]::WriteAllLines($cfg, [string[]]$lines.ToArray(), (New-Object System.Text.UTF8Encoding($false)))   # no byte-order mark: the menu reads it as plain text
}

# T99z99 gc2pc_cardslots: slot B for every game and the menu is memorycards.ini's slot_b= (launcher.cfg card_b= is kept in step)
function Set-CardSlotB($value) {
  $f = Join-Path $root "memorycards.ini"; $a = ""
  if (Test-Path $f) { foreach ($l in [System.IO.File]::ReadAllLines($f)) { if ($l -like "slot_a=*") { $a = $l.Substring(7).Trim() } } }
  if ($value -and $value -eq $a) { $a = "" }   # one card in one slot
  $lines = @("; gc2pc: the memory cards in the console, for every converted game and the GameCube Menu (paths: the gc2pc folder or full paths).",
             "; slot_a empty: slot A is each game's own saves folder.  slot_b empty: no card.  A game's own card_b= (its Memory cards window) wins for slot B.",
             "slot_a=$a", "slot_b=$value")
  [System.IO.File]::WriteAllLines($f, [string[]]$lines)
  Set-MenuCfg "card_b" $value
}

# ------------------------------------------------------------------ game art from Wikipedia / Wikimedia Commons
$script:UA = "gc2pc-GameCubeMenu/1.1 (local game launcher; box art lookup; https://github.com/)"
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12   # Windows PowerShell 5.1: Wikipedia needs TLS 1.2
# (pilicense=any: a game's box art on Wikipedia is a non-free picture; the API leaves those out unless asked)
function Wiki-Get($url) {
  try { return Invoke-RestMethod -Uri $url -Headers @{ "User-Agent" = $script:UA } -TimeoutSec 20 } catch { return $null }
}
function Search-Name($name) {   # "Legend of Zelda, The - The Wind Waker (USA) (v1.02)" -> "The Legend of Zelda: The Wind Waker"
  $n = $name -replace '\s*\((USA|Europe|Japan|En,Fr,De|v\d+(\.\d+)?|Disc \d)\)', '' -replace '\s+', ' '
  $n = $n.Trim()
  if ($n -match '^(.+?), The( - (.+))?$') { $n = "The " + $Matches[1] + $(if ($Matches[3]) { ": " + $Matches[3] } else { "" }) }
  return ($n -replace ' - ', ': ')
}
function Save-Png($url, $path) {   # any picture -> PNG, at most 1024 pixels high
  $tmp = [System.IO.Path]::GetTempFileName()
  try {
    Invoke-WebRequest -Uri $url -Headers @{ "User-Agent" = $script:UA } -OutFile $tmp -TimeoutSec 60 -UseBasicParsing | Out-Null
    $img = [System.Drawing.Image]::FromFile($tmp)
    try {
      $h = [Math]::Min(1024, $img.Height); $w = [int][Math]::Round($img.Width * $h / [double]$img.Height)
      $bmp = New-Object System.Drawing.Bitmap($w, $h)
      $gr = [System.Drawing.Graphics]::FromImage($bmp); $gr.InterpolationMode = "HighQualityBicubic"; $gr.DrawImage($img, 0, 0, $w, $h); $gr.Dispose()
      New-Item -ItemType Directory -Force (Split-Path $path -Parent) | Out-Null
      $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
    } finally { $img.Dispose() }
    return $true
  } catch { return $false } finally { Remove-Item $tmp -Force -ErrorAction SilentlyContinue }
}
function Find-Cover($title) {   # the game's Wikipedia article (a GameCube game) -> its lead picture: the box art
  $q = [uri]::EscapeDataString("$title GameCube video game")
  $r = Wiki-Get "https://en.wikipedia.org/w/api.php?action=query&list=search&srsearch=$q&srlimit=5&format=json"
  if (-not $r) { return $null }
  foreach ($hit in $r.query.search) {
    if ($hit.title -match 'disambiguation|^List of') { continue }
    $t = [uri]::EscapeDataString($hit.title)
    $p = Wiki-Get "https://en.wikipedia.org/w/api.php?action=query&prop=pageimages&piprop=original&pilicense=any&titles=$t&format=json"
    if (-not $p) { continue }
    foreach ($pg in $p.query.pages.PSObject.Properties.Value) { if ($pg.original -and $pg.original.source) { return [pscustomobject]@{ Page = $hit.title; Url = $pg.original.source } } }
  }
  return $null
}
function Find-Commons($title, $words) {   # a Wikimedia Commons file whose name has the game's title and one of the words
  $q = [uri]::EscapeDataString("$title $($words[0])")
  $r = Wiki-Get "https://commons.wikimedia.org/w/api.php?action=query&list=search&srsearch=$q&srnamespace=6&srlimit=10&format=json"
  if (-not $r) { return $null }
  $key = ($title -replace '[^A-Za-z0-9 ]', '').ToLower().Split(' ', [StringSplitOptions]::RemoveEmptyEntries) | Select-Object -First 3
  foreach ($hit in $r.query.search) {
    $n = $hit.title.ToLower()
    if (-not ($words | Where-Object { $n -like "*$_*" })) { continue }
    if (@($key | Where-Object { $n -notlike "*$_*" }).Count) { continue }
    $t = [uri]::EscapeDataString($hit.title)
    $i = Wiki-Get "https://commons.wikimedia.org/w/api.php?action=query&prop=imageinfo&iiprop=url&titles=$t&format=json"
    if (-not $i) { continue }
    foreach ($pg in $i.query.pages.PSObject.Properties.Value) { if ($pg.imageinfo) { return $pg.imageinfo[0].url } }
  }
  return $null
}
# T99z62: game art from GameTDB by game ID (art.gametdb.com/wii/<kind>/<region>/<ID>.png; GameCube games are under "wii").
# T99z58 looked every game up on Wikipedia: Wikipedia answered the first game and then nothing (only Animal Crossing's box was
# saved), and Wikimedia Commons has almost no 3D box or disc pictures.  Wikipedia stays as the fallback for the front cover.
function Tdb-Regions($id) {
  $r = @(switch ($id.Substring(3, 1)) { "E" { @("US") } "P" { @("EN", "FR", "DE", "ES", "IT", "NL", "AU") } "J" { @("JA") } "K" { @("KO") } "D" { @("DE", "EN") } "F" { @("FR", "EN") } "S" { @("ES", "EN") } "I" { @("IT", "EN") } default { } })
  return @($r + @("US", "EN", "JA") | Select-Object -Unique)
}
function Tdb-Get($kinds, $id, $path) {   # the first of these kinds / regions GameTDB has -> $path
  foreach ($k in $kinds) { foreach ($rg in (Tdb-Regions $id)) {
    if (Save-Png "https://art.gametdb.com/wii/$k/$rg/$id.png" $path) { return $true }
  } }
  return $false
}
function Download-Art {
  $all = @(); if (Test-Path $ports) { foreach ($d in Get-ChildItem $ports -Directory) { if ($d.Name -ne "GameCube Menu" -and (Test-Path (Join-Path $d.FullName "port.json"))) { $all += $d } } }
  if (-not $all.Count) { Say "No converted games yet."; return }
  $f = New-Object System.Windows.Forms.Form; Dark $f; $f.Text = "Download game art"; $f.Size = New-Object System.Drawing.Size(560, 170); $f.StartPosition = "CenterScreen"; $f.TopMost = $true
  $l = New-Object System.Windows.Forms.Label; $l.Dock = "Fill"; $l.Padding = New-Object System.Windows.Forms.Padding(12); $f.Controls.Add($l)
  $f.Show(); [System.Windows.Forms.Application]::DoEvents()
  $n2 = 0; $n3 = 0; $nd = 0; $k = 0; $miss = @()
  foreach ($d in $all) {
    $k++
    try {
      $pj = Load-Json (Join-Path $d.FullName "port.json"); $id = $(if ($pj -and $pj.id) { [string]$pj.id } else { "" })
      $title = Search-Name $d.Name; $art = Join-Path $d.FullName "art"
      $l.Text = "($k of $($all.Count)) $title  [$id]`n`nFront cover: $n2   3D box: $n3   Disc: $nd"; [System.Windows.Forms.Application]::DoEvents()
      $c2 = Join-Path $art "cover2d.png"; $c3 = Join-Path $art "cover3d.png"; $cd = Join-Path $art "disc.png"
      $got2 = Test-Path $c2; $got3 = Test-Path $c3; $gotd = Test-Path $cd
      if ($id.Length -eq 6) {
        if (-not $got2) { $got2 = Tdb-Get @("coverHQ", "cover") $id $c2 }
        if (-not $got3) { $got3 = Tdb-Get @("cover3D") $id $c3 }
        if (-not $gotd) { $gotd = Tdb-Get @("disc") $id $cd }
      }
      if (-not $got2) { $c = Find-Cover $title; if ($c) { $got2 = Save-Png $c.Url $c2 } }
      if ($got2) { $n2++ }; if ($got3) { $n3++ }; if ($gotd) { $nd++ }
      if (-not ($got2 -and $got3 -and $gotd)) { $miss += "$($d.Name)$(if (-not $got2) { ' (front)' })$(if (-not $got3) { ' (3D)' })$(if (-not $gotd) { ' (disc)' })" }
    } catch { $miss += "$($d.Name) (error: $($_.Exception.Message))" }
  }
  $f.Close()
  $msg = "Front cover: $n2 of $($all.Count) games.  3D box: $n3.  Disc: $nd.`n`nThe menu draws a 3D case and a disc from the front cover where no picture was found."
  if ($miss.Count) { $msg += "`n`nNot found for: " + (($miss | Select-Object -First 25) -join ", ") + $(if ($miss.Count -gt 25) { " and $($miss.Count - 25) more" } else { "" }) + "`n(you can put your own pictures in Ports\<game>\art: cover2d.png, cover3d.png, disc.png)" }
  Say $msg "Download game art"
}

# ------------------------------------------------------------------ T99z70 gc2pc_gbacarts: the Game Boy library for the Game Boy Player
# gc2pc\GBA\<game>\gba.json  { title, code, header, rom, save, md5, nointro, converted }   and   gc2pc\GBA\<game>\art\
#   cover2d.png (front of the box), cover3d.png (3D box), cart.png (cartridge).  The menu draws a 3D box and a cartridge from the
#   front of the box where those pictures are missing.  The menu shows these games on its Game Boy page (Y on the Games page when
#   the Game Boy Player disc is chosen).  Nothing here changes a converted GameCube game.
function Json-Str($v) { return '"' + ([string]$v -replace '\\', '\\' -replace '"', '\"') + '"' }   # plain escaping only: the menu's reader knows \\ and \"
function Write-Utf8($path, $text) { [System.IO.File]::WriteAllText($path, $text, (New-Object System.Text.UTF8Encoding($false))) }
function Read-GbaHeader($path) {   # title and game code from the cartridge header; $null when it is not a GBA ROM
  try { $s = [System.IO.File]::OpenRead($path) } catch { return $null }
  try { $b = New-Object byte[] 0xC0; if ($s.Read($b, 0, 0xC0) -lt 0xC0) { return $null } } finally { $s.Close() }
  if ($b[0xB2] -ne 0x96) { return $null }   # the header's fixed value
  $t = [System.Text.Encoding]::ASCII.GetString($b, 0xA0, 12).Trim([char]0, ' ')
  $c = [System.Text.Encoding]::ASCII.GetString($b, 0xAC, 4).Trim([char]0, ' ')
  return [pscustomobject]@{ Title = $t; Code = $c }
}
function Read-GbHeader($path) {   # T99z85: a Game Boy / Game Boy Color cartridge: title, system (GBC when it has Game Boy Color
  # colours: header byte 0x143 bit 7); $null when the header's checksum does not match (not a Game Boy ROM)
  try { $s = [System.IO.File]::OpenRead($path) } catch { return $null }
  try { $b = New-Object byte[] 0x150; if ($s.Read($b, 0, 0x150) -lt 0x150) { return $null } } finally { $s.Close() }
  $x = 0; for ($i = 0x134; $i -le 0x14C; $i++) { $x = ($x - $b[$i] - 1) -band 0xFF }
  if ($x -ne $b[0x14D]) { return $null }
  $cgb = ($b[0x143] -band 0x80) -ne 0
  $t = [System.Text.Encoding]::ASCII.GetString($b, 0x134, $(if ($cgb) { 15 } else { 16 })) -replace '[^\x20-\x7E]', ''
  return [pscustomobject]@{ Title = $t.Trim(); Code = ""; System = $(if ($cgb) { "GBC" } else { "GB" }) }
}
$script:gbExt = @(".gba", ".gb", ".gbc", ".sgb")   # T99z85
function Gba-Name($n) { return (($n -replace '[\\/:*?"<>|]', '_').Trim(' ', '.')) }
function Gba-Entries {
  $all = @(); if (-not (Test-Path $gbaDir)) { return $all }
  foreach ($d in Get-ChildItem $gbaDir -Directory) { $j = Load-Json (Join-Path $d.FullName "gba.json"); if ($j) { $all += [pscustomobject]@{ Dir = $d.FullName; Name = $d.Name; J = $j } } }
  return $all
}
function Save-GbaJson($dir, $j) {
  $conv = $(if ($j.converted) { "true" } else { "false" })
  $sy = $(if ($j.system) { [string]$j.system } else { "GBA" })   # T99z85
  $t = "{`r`n  ""title"": $(Json-Str $j.title),`r`n  ""code"": $(Json-Str $j.code),`r`n  ""system"": $(Json-Str $sy),`r`n  ""header"": $(Json-Str $j.header),`r`n  ""rom"": $(Json-Str $j.rom),`r`n  ""save"": $(Json-Str $j.save),`r`n  ""md5"": $(Json-Str $j.md5),`r`n  ""nointro"": $(Json-Str $j.nointro),`r`n  ""converted"": $conv`r`n}`r`n"
  New-Item -ItemType Directory -Force $dir | Out-Null; Write-Utf8 (Join-Path $dir "gba.json") $t
}
# the No-Intro list of GBA ROMs (name, game code, size, md5), from libretro-database; kept in GBA\nointro_gba.dat for 30 days
# T99z85: of each system: GBA, GBC (nointro_gbc.dat), GB (nointro_gb.dat)
function Sys-Long($sys) { return $(if ($sys -eq "GBC") { "Game Boy Color" } elseif ($sys -eq "GB") { "Game Boy" } else { "Game Boy Advance" }) }
function Get-NoIntro($sys = "GBA") {
  if (-not $sys) { $sys = "GBA" }
  $p = Join-Path $gbaDir ("nointro_" + $sys.ToLower() + ".dat")
  $old = -not (Test-Path $p) -or ((Get-Date) - (Get-Item $p).LastWriteTime).TotalDays -gt 30
  if ($old) {
    New-Item -ItemType Directory -Force $gbaDir | Out-Null
    try { Invoke-WebRequest -Uri ("https://raw.githubusercontent.com/libretro/libretro-database/master/metadat/no-intro/Nintendo%20-%20" + ((Sys-Long $sys) -replace ' ', '%20') + ".dat") -Headers @{ "User-Agent" = $script:UA } -OutFile "$p.tmp" -TimeoutSec 120 -UseBasicParsing | Out-Null; Move-Item -Force "$p.tmp" $p } catch { Remove-Item "$p.tmp" -Force -ErrorAction SilentlyContinue }
  }
  if (-not (Test-Path $p)) { return @() }
  $list = New-Object System.Collections.ArrayList
  foreach ($m in [regex]::Matches([System.IO.File]::ReadAllText($p), '(?s)game \(\s*name "([^"]*)"(.*?)\n\)')) {
    $body = $m.Groups[2].Value
    $ser = [regex]::Match($body, 'serial "([^"]*)"').Groups[1].Value
    $md5 = [regex]::Match($body, ' md5 ([0-9A-Fa-f]{32})').Groups[1].Value
    $size = [regex]::Match($body, ' size (\d+)').Groups[1].Value
    [void]$list.Add([pscustomobject]@{ Name = $m.Groups[1].Value; Serial = $ser; Md5 = $md5.ToLower(); Size = $size })
  }
  return $list
}
function Find-NoIntro($list, $md5, $code, $size, $fileName) {   # the ROM's own entry: by checksum, else by game code (+ size), else by name
  if ($md5) { foreach ($e in $list) { if ($e.Md5 -eq $md5) { return $e.Name } } }
  $bad = '\((Virtual Console|Beta|Proto|Demo|Sample|Kiosk|Debug|Pirate|Hack)'
  if ($code.Length -eq 4) {
    $c = @($list | Where-Object { $_.Serial -eq $code -and $_.Name -notmatch $bad })
    if (-not $c.Count) { $c = @($list | Where-Object { $_.Serial -eq $code }) }
    $s = @($c | Where-Object { $_.Size -eq [string]$size }); if ($s.Count) { $c = $s }
    if ($c.Count) { return ($c | Sort-Object { $_.Name.Length } | Select-Object -First 1).Name }
  }
  $key = Norm-Name $fileName
  $m = @($list | Where-Object { $_.Name -notmatch $bad -and (Norm-Name $_.Name) -eq $key })
  if ($m.Count) { $u = @($m | Where-Object { $_.Name -match '\(USA' }); return $(if ($u.Count) { $u[0].Name } else { $m[0].Name }) }
  return ""
}
function Norm-Name($n) { return (($n -replace '\([^)]*\)|\[[^\]]*\]', '' -replace '[^A-Za-z0-9]', '').ToLower()) }
function Thumb-Url($kind, $name, $sys = "GBA") {   # libretro-thumbnails file names: these characters become _
  $f = ($name -replace '[&*/:`<>?\\|"]', '_') + ".png"
  return "https://raw.githubusercontent.com/libretro-thumbnails/Nintendo_-_" + ((Sys-Long $sys) -replace ' ', '_') + "/master/$kind/" + [uri]::EscapeDataString($f)
}
function Download-GbaArt($entries, $quiet) {
  if (-not $entries.Count) { if (-not $quiet) { Say "No Game Boy games yet: use 'Add Game Boy games folder...' first." "Game Boy games" }; return "" }
  $f = New-Object System.Windows.Forms.Form; Dark $f; $f.Text = "Game Boy box art"; $f.Size = New-Object System.Drawing.Size(560, 170); $f.StartPosition = "CenterScreen"; $f.TopMost = $true
  $l = New-Object System.Windows.Forms.Label; $l.Dock = "Fill"; $l.Padding = New-Object System.Windows.Forms.Padding(12); $f.Controls.Add($l)
  $f.Show(); $l.Text = "Reading the lists of Game Boy games..."; [System.Windows.Forms.Application]::DoEvents()
  $lists = @{}; $n2 = 0; $k = 0; $miss = @()
  foreach ($e in $entries) {
    $k++; $j = $e.J
    $sy = $(if ($j.system) { [string]$j.system } else { "GBA" })   # T99z85: the list and the pictures of the game's own system
    if (-not $lists.ContainsKey($sy)) { $lists[$sy] = @(Get-NoIntro $sy) }
    $list = $lists[$sy]
    try {
      $l.Text = "($k of $($entries.Count)) $($j.title)  [$($j.code)]`n`nFront covers found: $n2"; [System.Windows.Forms.Application]::DoEvents()
      if (-not $j.nointro -and $list.Count) {
        $size = $(if ($j.rom -and (Test-Path $j.rom)) { (Get-Item $j.rom).Length } else { 0 })
        $j.nointro = Find-NoIntro $list $j.md5 $j.code $size $j.title
        if ($j.nointro) { Save-GbaJson $e.Dir $j }
      }
      $c2 = Join-Path $e.Dir "art\cover2d.png"; $got = Test-Path $c2
      if (-not $got -and $j.nointro) { $got = Save-Png (Thumb-Url "Named_Boxarts" $j.nointro $sy) $c2 }
      $lg = Join-Path $e.Dir "art\logo.png"   # T99z71: the game's logo, for the label of the cartridge the menu draws
      if (-not (Test-Path $lg) -and $j.nointro) { [void](Save-Png (Thumb-Url "Named_Logos" $j.nointro $sy) $lg) }
      if ($got) { $n2++ } else { $miss += $j.title }
    } catch { $miss += "$($j.title) (error: $($_.Exception.Message))" }
  }
  $f.Close()
  $msg = "Front of the box: $n2 of $($entries.Count) games."
  if ($miss.Count) { $msg += "`n`nNot found for: " + (($miss | Select-Object -First 25) -join ", ") + $(if ($miss.Count -gt 25) { " and $($miss.Count - 25) more" } else { "" }) }
  $msg += "`n`n3D boxes and cartridges: no free online collection has them for Game Boy games. Until you add them, the menu draws a 3D box from the front of the box, and a plain cartridge with the game's logo. For real pictures, download a set named by No-Intro names (3D boxes or cartridges) and use 'Add Game Boy art from a folder...', or put your own in GBA\<game>\art (cover3d.png, cart.png)."
  return $msg
}
function Import-GbaFolder($folder, [bool]$sub, $only = "") {
  # T99z88: $only = "gba" takes the .gba files; "gbc" / "gb" take .gb, .gbc and .sgb (the header says which list a game goes on)
  $ext = $(if ($only -eq "gba") { @(".gba") } elseif ($only) { @(".gb", ".gbc", ".sgb") } else { $script:gbExt })
  $roms = @($(if ($sub) { Get-ChildItem -LiteralPath $folder -File -Recurse -ErrorAction SilentlyContinue } else { Get-ChildItem -LiteralPath $folder -File -ErrorAction SilentlyContinue }) | Where-Object { $ext -contains $_.Extension.ToLower() })
  if (-not $roms.Count) { Say "No $(if ($only) { $script:romSys[$only][1] + ' ' } else { 'Game Boy ' })games ($($ext -join ', ')) in $folder.`n`n(Unzip .zip / .7z ROMs first.)" "Game Boy games"; return }
  New-Item -ItemType Directory -Force $gbaDir | Out-Null
  $added = @(); $bad = @()
  foreach ($r in $roms) {
    $isGba = $r.Extension.ToLower() -eq ".gba"   # T99z85
    $h = $(if ($isGba) { Read-GbaHeader $r.FullName } else { Read-GbHeader $r.FullName }); if (-not $h) { $bad += $r.Name; continue }
    $name = Gba-Name ([System.IO.Path]::GetFileNameWithoutExtension($r.Name)); $dir = Join-Path $gbaDir $name
    $old = Load-Json (Join-Path $dir "gba.json")
    $sav = [System.IO.Path]::ChangeExtension($r.FullName, ".sav")
    $j = [pscustomobject]@{ title = $name; code = $h.Code; system = $(if ($isGba) { "GBA" } else { $h.System }); header = $h.Title; rom = $r.FullName; save = $(if (Test-Path $sav) { $sav } else { "" })
                            md5 = (Get-FileHash $r.FullName -Algorithm MD5).Hash.ToLower(); nointro = $(if ($old -and $old.nointro) { [string]$old.nointro } else { "" })
                            converted = [bool]($old -and $old.converted) }
    Save-GbaJson $dir $j; $added += [pscustomobject]@{ Dir = $dir; Name = $name; J = $j }
  }
  if (-not $only) { Set-MenuCfg "gba_roms" $folder }
  $msg = "Added $($added.Count) Game Boy game(s) to the menu's Game Boy library."
  if ($only -eq "gbc" -or $only -eq "gb") {   # T99z88: say where the other kind went
    $nc = @($added | Where-Object { $_.J.system -eq "GBC" }).Count; $ng = $added.Count - $nc
    $msg += "`n($nc Game Boy Color, $ng original Game Boy: each is on its own list.)"
  }
  if ($bad.Count) { $msg += "`n`nNot Game Boy ROMs: " + (($bad | Select-Object -First 10) -join ", ") }
  $art = Download-GbaArt $added $true
  if ($art) { $msg += "`n`n" + $art }
  $msg += "`n`nThey appear on the Game Boy lists: Y on the Games page shows the Game Boy Advance games, Y again the Game Boy Color games, then the Game Boy games.`nBefore one can be played it has to be converted: Launcher Settings > Game Boy games > Convert Game Boy games."
  Say $msg "Game Boy games"
}
# T99z82 gc2pc_gbaconv: convert Game Boy games.  The tick list of the Game Boy library (converted games are marked); the ticked games go
# to gba_queue.txt and Installer.ps1 -GbaQueue converts them one after another (each: discovery, translation, gba.dll in its folder).
function Start-GbaConversion([string[]]$dirs) {
  if (-not $dirs.Count) { return }
  $busy = @(Get-CimInstance Win32_Process -Filter "Name='powershell.exe'" -ErrorAction SilentlyContinue | Where-Object { $_.CommandLine -like "*Installer.ps1*" })
  if ($busy.Count) { Say "A conversion is already running. Wait for it to finish, then convert the Game Boy games." "Convert Game Boy games"; return }
  [System.IO.File]::WriteAllLines((Join-Path $root "gba_queue.txt"), [string[]]$dirs, (New-Object System.Text.UTF8Encoding($false)))
  Start-Process powershell -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$(Join-Path $root 'Installer.ps1')`"", "-GbaQueue") | Out-Null
  Say ("Converting $($dirs.Count) Game Boy game(s). A console window shows the progress (a few minutes for each game). A converted game plays when its cartridge is in the Game Boy Player.") "Convert Game Boy games"
}
function Show-GbaConvert {
  $entries = @(Gba-Entries)
  if (-not $entries.Count) { Say "No Game Boy games yet: use 'Add Game Boy games folder...' first." "Convert Game Boy games"; return }
  $games = @($entries | ForEach-Object { [pscustomobject]@{ Name = $_.Name; Id = $(if ($_.J.code) { [string]$_.J.code } elseif ($_.J.system) { [string]$_.J.system } else { "GBA" }); Path = $_.Dir; Done = [bool]$_.J.converted } })   # T99z85: GB / GBC games have no game code
  Show-ChooseList $games "the Game Boy library" { param($p) Start-GbaConversion $p }
}
function Import-GbaArtFolder {
  $entries = Gba-Entries
  if (-not $entries.Count) { Say "No Game Boy games yet: use 'Add Game Boy games folder...' first." "Game Boy games"; return }
  $p = Pick-Folder "Choose a folder of Game Boy Advance pictures (named like the games, e.g. 'Kirby - Nightmare in Dream Land (USA).png')"
  if (-not $p) { return }
  $dlg = New-Object System.Windows.Forms.Form; Dark $dlg; $dlg.Text = "What are these pictures?"; $dlg.Size = New-Object System.Drawing.Size(520, 150); $dlg.StartPosition = "CenterScreen"; $dlg.TopMost = $true
  $row = New-Object System.Windows.Forms.FlowLayoutPanel; $row.Dock = "Fill"; $row.Padding = New-Object System.Windows.Forms.Padding(12); $dlg.Controls.Add($row)
  $script:artKind = $null
  foreach ($k in @(@("Front of the box", "cover2d"), @("3D box", "cover3d"), @("Cartridge", "cart"))) {
    $b = New-Object System.Windows.Forms.Button; $b.Text = $k[0]; $b.Tag = $k[1]; $b.Width = 150; $b.Height = 40; $b.FlatStyle = "Flat"; $b.BackColor = [System.Drawing.Color]::FromArgb(52, 52, 60)
    $b.Add_Click({ $script:artKind = $this.Tag; $dlg.Close() }); $row.Controls.Add($b)
  }
  [void]$dlg.ShowDialog(); if (-not $script:artKind) { return }
  $pics = @(Get-ChildItem $p -File -Recurse -Depth 1 -ErrorAction SilentlyContinue | Where-Object { $_.Extension -in ".png", ".jpg", ".jpeg" })
  $byFull = @{}; $byKey = @{}
  foreach ($q in $pics) { $b = [System.IO.Path]::GetFileNameWithoutExtension($q.Name); $byFull[$b.ToLower()] = $q.FullName; $nk = Norm-Name $b; if (-not $byKey.ContainsKey($nk)) { $byKey[$nk] = $q.FullName } }
  $n = 0; $miss = @()
  foreach ($e in $entries) {
    $src = $null
    if ($e.J.nointro) { $src = $byFull[([string]$e.J.nointro -replace '[&*/:`<>?\\|"]', '_').ToLower()] }
    if (-not $src) { $src = $byKey[(Norm-Name $(if ($e.J.nointro) { [string]$e.J.nointro } else { [string]$e.J.title }))] }
    if (-not $src) { $src = $byKey[(Norm-Name ([string]$e.J.title))] }
    if ($src -and (Save-PngFile $src (Join-Path $e.Dir "art\$($script:artKind).png"))) { $n++ } else { $miss += $e.J.title }
  }
  $msg = "Pictures added for $n of $($entries.Count) games."; if ($miss.Count) { $msg += "`n`nNo picture for: " + (($miss | Select-Object -First 25) -join ", ") }
  Say $msg "Game Boy games"
}
function Save-PngFile($src, $path) {   # a picture on disk -> PNG, at most 1024 pixels high
  try {
    $img = [System.Drawing.Image]::FromFile($src)
    try {
      $h = [Math]::Min(1024, $img.Height); $w = [int][Math]::Round($img.Width * $h / [double]$img.Height)
      $bmp = New-Object System.Drawing.Bitmap($w, $h)
      $gr = [System.Drawing.Graphics]::FromImage($bmp); $gr.InterpolationMode = "HighQualityBicubic"; $gr.DrawImage($img, 0, 0, $w, $h); $gr.Dispose()
      New-Item -ItemType Directory -Force (Split-Path $path -Parent) | Out-Null
      $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
    } finally { $img.Dispose() }
    return $true
  } catch { return $false }
}

# ------------------------------------------------------------------ actions
switch ($Action) {
  "Convert" { Show-Choose }
  "AddFolder" {   # T99z71: a disc folder, or a folder of games (and its subfolders when ticked)
    $pick = Pick-SourceFolder "Add GameCube games from a folder" $romDir $true
    if ($pick) {
      $games = @(Find-GamesIn $pick.Path $pick.Sub)
      if (-not $games.Count) { Say "No GameCube games found in $($pick.Path)$(if (-not $pick.Sub) { ' (subfolders not searched: tick ''Look in subfolders'')' }).`n`nA game is a .iso / .gcm file or an extracted disc folder (with 'sys' and 'files')." }
      elseif ($games.Count -eq 1 -and $games[0].Path -eq $pick.Path) { Start-Conversion @($games[0].Path) }   # the folder is one extracted disc, as before
      else { Show-ChooseList $games $pick.Path }
    }
  }
  "AddImage" {
    $p = Pick-File "Choose a GameCube disc image" "GameCube disc images (*.iso;*.gcm)|*.iso;*.gcm" $romDir
    if ($p) { $i = Read-Id $p; if (-not $i -or -not $i.IsGC) { Say "That file is not a GameCube disc image (only raw .iso / .gcm; convert .rvz / .ciso in Dolphin first)." } else { Start-Conversion @($p) } }
  }
  "Universal" {
    $form = New-Object System.Windows.Forms.Form; Dark $form; $form.TopMost = $true
    $list = [pscustomobject]@{ BackColor = [System.Drawing.Color]::FromArgb(34, 34, 40) }
    function SelectedAll { return @() }
    try { . (Join-Path $root "Launcher_tools.ps1"); Show-UniversalSettings $null } catch { Say "Universal settings could not open: $($_.Exception.Message)" }
  }
  "RetroAchievements" {   # T99z98 gc2pc_retroach: the gc2pc launcher's sign-in window
    $form = New-Object System.Windows.Forms.Form; Dark $form; $form.TopMost = $true
    $list = [pscustomobject]@{ BackColor = [System.Drawing.Color]::FromArgb(34, 34, 40) }
    function SelectedAll { return @() }
    try { . (Join-Path $root "Launcher_tools.ps1"); Show-RetroAchievements } catch { Say "RetroAchievements could not open: $($_.Exception.Message)" }
  }
  "TexturePacks" { $t = Join-Path $root "TexturePacks"; New-Item -ItemType Directory -Force $t | Out-Null; Start-Process explorer.exe "`"$t`"" }
  "DownloadArt" { Download-Art }
  "DownloadArtAll" {   # T99z83: the Games list's UI options (Z): every GameCube game's art, then every Game Boy game's box art
    Download-Art
    $e = @(Gba-Entries); if ($e.Count) { $m = Download-GbaArt $e $false; if ($m) { Say $m "Game Boy box art" } }
  }
  "CardImage" {
    $p = Pick-File "Insert a memory card into slot B" "Memory card images (*.raw;*.gcp;*.mci)|*.raw;*.gcp;*.mci|All files (*.*)|*.*" (Join-Path $env:APPDATA "Dolphin Emulator\GC")
    if ($p) { Set-CardSlotB $p }   # T99z99
  }
  "CardFolder" { $p = Pick-Folder "Choose a folder of .gci saves for slot B"; if ($p) { Set-CardSlotB $p } }   # T99z99
  "MakeMenu" {
    $p = Pick-File "Choose your GameCube BIOS file (a dump of your console's boot ROM, 2 MB)" "GameCube BIOS (*.bin)|*.bin|All files (*.*)|*.*" (Join-Path (Split-Path $root -Parent) "BIOS")
    if ($p) { Start-Process powershell -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$(Join-Path $root 'Installer.ps1')`"", "-Menu", "`"$p`"") | Out-Null }
  }
  "GbaImport" {   # T99z70; T99z71: with "Look in subfolders"
    $start = $(if (Test-Path $gbaRomDir) { $gbaRomDir } else { Split-Path $romDir -Parent })
    $pick = Pick-SourceFolder "Add Game Boy Advance games (.gba) from a folder" $start $true
    if ($pick) { Import-GbaFolder $pick.Path $pick.Sub }
  }
  "GbaBios" {   # T99z70
    $p = Pick-File "Choose your Game Boy Advance BIOS file (a dump of your own Game Boy Advance, 16 KB)" "Game Boy Advance BIOS (*.bin;*.rom)|*.bin;*.rom|All files (*.*)|*.*" (Join-Path (Split-Path $root -Parent) "BIOS\GBA")
    if ($p) { if ((Get-Item $p).Length -ne 16384) { Say "That file is not a Game Boy Advance BIOS (it must be exactly 16 KB)." "Game Boy games" } else { Set-MenuCfg "gba_bios" $p } }
  }
  "GbBios" {   # T99z85: the Game Boy Color BIOS (2304 bytes) or the Game Boy BIOS (256 bytes), told apart by size
    $p = Pick-File "Choose your Game Boy Color BIOS (2304 bytes) or Game Boy BIOS (256 bytes), dumped from your own console" "Game Boy BIOS (*.bin;*.rom)|*.bin;*.rom|All files (*.*)|*.*" (Join-Path (Split-Path $root -Parent) "BIOS")
    if ($p) { $len = (Get-Item $p).Length
      if ($len -eq 2304) { Set-MenuCfg "gbc_bios" $p } elseif ($len -eq 256) { Set-MenuCfg "gb_bios" $p }
      else { Say "That file is not a Game Boy Color BIOS (2304 bytes) or a Game Boy BIOS (256 bytes)." "Game Boy games" } }
  }
  "GbaArt" { $m = Download-GbaArt (Gba-Entries) $false; if ($m) { Say $m "Game Boy box art" } }   # T99z70
  "GbaArtFolder" { Import-GbaArtFolder }   # T99z70
  "GbaConvert" { Show-GbaConvert }   # T99z71; T99z82: the Game Boy converter is part of gc2pc now
  { $_ -in "RomFolderGC", "RomFolderGBA", "RomFolderGBC", "RomFolderGB" } {   # T99z88 gc2pc_romfolders: one system's games folder
    $sys = $Action.Substring(9).ToLower(); $long = $script:romSys[$sys][1]
    $pick = Pick-SourceFolder "$long games folder" (Get-RomDir $sys) $true
    if ($pick) {
      Set-MenuCfg "rom_$sys" $pick.Path
      if ($sys -eq "gc") {
        $romDir = $pick.Path; $n = @(Find-GamesIn $pick.Path $true).Count
        Say "GameCube games folder: $($pick.Path)`n`n$n GameCube game(s) found there. 'Convert games...' lists them."
      } else { Import-GbaFolder $pick.Path $pick.Sub $sys }
    }
  }
  default { Say "GameCube_Menu_tools.ps1: unknown action '$Action'." }
}
