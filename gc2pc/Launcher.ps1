<#
 gc2pc launcher: lists the games you have converted, adds new games for conversion, and starts them.
 The games it starts are native Windows programs produced by static recompilation - nothing here is an emulator.
#>
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
[System.Windows.Forms.Application]::EnableVisualStyles()

$root = $PSScriptRoot
$ports = Join-Path $root "Ports"
$statusDir = Join-Path $root "status"
$romDir = Join-Path (Split-Path $root -Parent) "Roms\GC"
$SUPPORTED = @{}   # T79: no list of special games; every game is shown by its own title and converted the same way
$script:convProc = $null

function Read-Id($path) {
  try {
    $f = if (Test-Path $path -PathType Container) { Join-Path $path "sys\boot.bin" } else { $path }
    if (-not (Test-Path $f)) { return $null }
    $s = [System.IO.File]::OpenRead($f); $b = New-Object byte[] 0x60; [void]$s.Read($b, 0, 0x60); $s.Close()
    $id = [System.Text.Encoding]::ASCII.GetString($b, 0, 6)
    $magic = ([int]$b[0x1C] -shl 24) -bor ([int]$b[0x1D] -shl 16) -bor ([int]$b[0x1E] -shl 8) -bor [int]$b[0x1F]
    $t = [System.Text.Encoding]::GetEncoding(28591).GetString($b, 0x20, 0x40).Split([char]0)[0].Trim()
    return [pscustomobject]@{ Id = $id; Title = $t; IsGC = ($magic -eq 0xC2339F3D -or $magic -eq -1036804291); Disc = [int]$b[6] }
  } catch { return $null }
}

# ------------------------------------------------------------------ window
$form = New-Object System.Windows.Forms.Form
$form.Text = "gc2pc - GameCube to PC"
$form.Size = New-Object System.Drawing.Size(900, 660)
$form.MinimumSize = New-Object System.Drawing.Size(720, 420)
$form.StartPosition = "CenterScreen"
$form.BackColor = [System.Drawing.Color]::FromArgb(24, 24, 28)
$form.ForeColor = [System.Drawing.Color]::White
$form.Font = New-Object System.Drawing.Font("Segoe UI", 10)

$header = New-Object System.Windows.Forms.Label
$header.Text = "Your converted GameCube games"
$header.Font = New-Object System.Drawing.Font("Segoe UI Semibold", 15)
$header.AutoSize = $true
$header.Location = New-Object System.Drawing.Point(16, 12)
$form.Controls.Add($header)

$sub = New-Object System.Windows.Forms.Label
$sub.Text = "Native Windows builds made by static recompilation of your own discs. Double-click a game to play."
$sub.ForeColor = [System.Drawing.Color]::FromArgb(170, 170, 180)
$sub.AutoSize = $true
$sub.Location = New-Object System.Drawing.Point(18, 46)
$form.Controls.Add($sub)

$images = New-Object System.Windows.Forms.ImageList
$images.ImageSize = New-Object System.Drawing.Size(96, 32)
$images.ColorDepth = "Depth32Bit"

$list = New-Object System.Windows.Forms.ListView
$list.View = "Details"
$list.FullRowSelect = $true
$list.MultiSelect = $true   # Ctrl/Shift-click: "Convert again" works on every selected game
$list.HideSelection = $false
$list.SmallImageList = $images
$list.BackColor = [System.Drawing.Color]::FromArgb(34, 34, 40)
$list.ForeColor = [System.Drawing.Color]::White
$list.BorderStyle = "None"
$list.Location = New-Object System.Drawing.Point(16, 76)
$list.Size = New-Object System.Drawing.Size(800, 400)
$list.Anchor = "Top,Bottom,Left,Right"
[void]$list.Columns.Add("Game", 330)
[void]$list.Columns.Add("ID", 80)
[void]$list.Columns.Add("Compatibility", 110)   # your verdict from the Compatibility tab, last time you tested
[void]$list.Columns.Add("Status", 160)
[void]$list.Columns.Add("Converted", 120)

# two tabs: the games, and a compatibility sheet (automatic result of the last run + your own notes)
$tabs = New-Object System.Windows.Forms.TabControl
$tabs.Location = New-Object System.Drawing.Point(16, 76)
$tabs.Size = New-Object System.Drawing.Size(690, 400)
$tabs.Anchor = "Top,Bottom,Left,Right"
$tabGames = New-Object System.Windows.Forms.TabPage; $tabGames.Text = "Games"; $tabGames.BackColor = $list.BackColor
$tabCompat = New-Object System.Windows.Forms.TabPage; $tabCompat.Text = "Compatibility"; $tabCompat.BackColor = $list.BackColor
$list.Dock = "Fill"; $tabGames.Controls.Add($list)
$tabs.TabPages.Add($tabGames); $tabs.TabPages.Add($tabCompat)
$form.Controls.Add($tabs)

$panel = New-Object System.Windows.Forms.FlowLayoutPanel
$panel.FlowDirection = "TopDown"
$panel.WrapContents = $false
$panel.Location = New-Object System.Drawing.Point(720, 76)
$panel.Size = New-Object System.Drawing.Size(160, 520)
$panel.AutoScroll = $true   # every button stays reachable on a small window
$panel.Anchor = "Top,Bottom,Right"
$form.Controls.Add($panel)

function New-Btn($text, $primary) {
  $b = New-Object System.Windows.Forms.Button
  $b.Text = $text
  $b.Width = 150; $b.Height = 36
  $b.FlatStyle = "Flat"
  $b.FlatAppearance.BorderSize = 0
  $b.Margin = New-Object System.Windows.Forms.Padding(0, 0, 0, 8)
  if ($primary) { $b.BackColor = [System.Drawing.Color]::FromArgb(88, 101, 242) } else { $b.BackColor = [System.Drawing.Color]::FromArgb(52, 52, 60) }
  $b.ForeColor = [System.Drawing.Color]::White
  $panel.Controls.Add($b)
  return $b
}
$btnPlay = New-Btn "Play" $true
$btnChoose = New-Btn "Choose games..." $false
$btnAddFolder = New-Btn "Add game folder..." $false
$btnAddIso = New-Btn "Add disc image..." $false
$btnRebuild = New-Btn "Convert again" $false
# T64c: how many games "Convert again" converts at the same time (convert.ini parallel_games, read by Installer.ps1 when a
# conversion starts; a conversion already running keeps its number)
$convIni = Join-Path $root "convert.ini"
function Get-ParallelGames {
  $n = 2
  if (Test-Path $convIni) { foreach ($l in @(Get-Content $convIni)) { if ($l -match '^\s*parallel_games\s*=\s*(\d+)') { $n = [int]$Matches[1] } } }
  return [Math]::Max(1, [Math]::Min(8, $n))
}
function Set-ParallelGames([int]$n) {
  $out = @(); $found = $false
  if (Test-Path $convIni) {
    foreach ($l in @(Get-Content $convIni)) { if ($l -match '^\s*parallel_games\s*=') { $out += "parallel_games=$n"; $found = $true } else { $out += $l } }
  }
  if (-not $found) { $out += "parallel_games=$n" }
  Set-Content -Path $convIni -Value $out
}
$lblPar = New-Object System.Windows.Forms.Label
$lblPar.Text = "Games converted at once"; $lblPar.AutoSize = $false; $lblPar.Width = 150; $lblPar.Height = 18
$lblPar.ForeColor = [System.Drawing.Color]::FromArgb(170, 170, 180); $lblPar.Margin = New-Object System.Windows.Forms.Padding(0, 0, 0, 2)
$panel.Controls.Add($lblPar)
$numPar = New-Object System.Windows.Forms.NumericUpDown
$numPar.Minimum = 1; $numPar.Maximum = 8; $numPar.Width = 150
$numPar.Value = [decimal](Get-ParallelGames)
$numPar.Margin = New-Object System.Windows.Forms.Padding(0, 0, 0, 8)
$panel.Controls.Add($numPar)
$numPar.Add_ValueChanged({
  Set-ParallelGames ([int]$numPar.Value)
  $status.Text = "Games converted at once: $([int]$numPar.Value) (used by the next conversion; each needs a few GB of memory while it compiles)"
})
$btnSettings = New-Btn "Settings file" $false
$btnFolder = New-Btn "Open game folder" $false
$btnTextures = New-Btn "Texture packs" $false
$btnLog = New-Btn "Conversion log" $false
$btnRemove = New-Btn "Remove" $false
# T62: "Universal settings" and "Memory cards" live in Launcher_tools.ps1; if it cannot load, the launcher works without them
$script:toolsOk = $false
try { . (Join-Path $root "Launcher_tools.ps1"); $script:toolsOk = $true } catch { $script:toolsErr = $_.Exception.Message }
if ($script:toolsOk) {
  $btnUniversal = New-Btn "Universal settings" $false
  $btnCards = New-Btn "Memory cards" $false
  $btnUniversal.Add_Click({ Show-UniversalSettings (Selected) })
  $btnCards.Add_Click({ Show-MemoryCards (Selected) })
  $btnPads = New-Btn "Controllers" $false   # T99z97 gc2pc_pads
  $btnPads.Add_Click({ Show-Controllers })
  $btnRa = New-Btn "RetroAchievements" $false   # T99z98 gc2pc_retroach: sign in (Casual mode)
  $btnRa.Add_Click({ Show-RetroAchievements })
}

$status = New-Object System.Windows.Forms.Label
$status.AutoSize = $false
$status.Height = 24
$status.Dock = "Bottom"
$status.ForeColor = [System.Drawing.Color]::FromArgb(170, 170, 180)
$status.Padding = New-Object System.Windows.Forms.Padding(16, 0, 0, 4)
$form.Controls.Add($status)

# ------------------------------------------------------------------ data
# T99z40: -ErrorAction Stop, so a file that is missing for a moment (the installer clears a game's folder before it copies the
# new build in and writes port.json last) is skipped quietly in this refresh instead of printing a red Get-Content error
function Load-Json($p) { try { return Get-Content $p -Raw -ErrorAction Stop | ConvertFrom-Json } catch { return $null } }

# ------------------------------------------------------------------ compatibility verdict (Games list)
# From your Boots / Graphics / Audio / Menu / Gameplay entries: Boots "No" = Not Booting (red); all five "Yes" and no
# notes = Working (gold, 100%); two or more "Partial" = Partial (yellow); more "Yes" than "No" = Working (green); else
# Partial.  The verdict is saved with the entries, so it stays after "Clear marks" until you test again.
$compatFile = Join-Path $root "compatibility.json"
$PICKS = @("Boots", "Graphics", "Audio", "Menu", "Gameplay")
function Get-Verdict($e) {
  if (-not $e) { return "" }
  $v = @{}; foreach ($n in $PICKS) { $v[$n] = [string]$e.$n }
  $filled = @($PICKS | Where-Object { $v[$_] }).Count
  if ($filled -eq 0) { return [string]$e.Verdict }   # cleared: keep the last verdict
  $yes = @($PICKS | Where-Object { $v[$_] -eq "Yes" }).Count
  $no = @($PICKS | Where-Object { $v[$_] -eq "No" }).Count
  $part = @($PICKS | Where-Object { $v[$_] -eq "Partial" }).Count
  if ($v["Boots"] -eq "No") { return "Not Booting" }
  if ($yes -eq $PICKS.Count -and -not ([string]$e.Notes).Trim()) { return "Working 100%" }   # everything Yes and nothing noted
  if ($part -ge 2) { return "Partial" }
  if ($yes -gt $no) { return "Working" }
  return "Partial"
}
function Verdict-Color($t) {
  switch ($t) {
    "Working 100%" { return [System.Drawing.Color]::FromArgb(255, 200, 40) }   # gold
    "Working"      { return [System.Drawing.Color]::FromArgb(110, 220, 110) }  # green
    "Partial"      { return [System.Drawing.Color]::FromArgb(240, 220, 90) }   # yellow
    "Not Booting"  { return [System.Drawing.Color]::FromArgb(255, 100, 100) }  # red
    default        { return [System.Drawing.Color]::FromArgb(140, 140, 150) }
  }
}
function Compat-Entry($data, $name, $id) {   # saved per game folder (Tiger Woods' two discs share one ID); older files used the ID
  if (-not $data) { return $null }
  $e = $data.$name; if (-not $e -and $id) { $e = $data.$id }
  return $e
}
function Add-VerdictCell($it, $e) {
  $t = Get-Verdict $e; if ($t -eq "Working 100%") { $show = "Working" } elseif ($t) { $show = $t } else { $show = "Not tested" }
  $sub = $it.SubItems.Add($show); $it.UseItemStyleForSubItems = $false; $sub.ForeColor = Verdict-Color $t
  if ($t -eq "Working 100%") { $sub.Font = New-Object System.Drawing.Font($list.Font, [System.Drawing.FontStyle]::Bold) }
}

function Refresh-List {
  $sel = $null; if ($list.SelectedItems.Count) { $sel = $list.SelectedItems[0].Tag.Name }
  $top = -1; if ($list.TopItem) { $top = $list.TopItem.Index }   # keep the scroll position across the rebuild
  $list.BeginUpdate(); $list.Items.Clear(); $images.Images.Clear()
  $seen = @{}; $cdata = Load-Json $compatFile
  if (Test-Path $ports) {
    foreach ($d in Get-ChildItem $ports -Directory) {
      $pj = Load-Json (Join-Path $d.FullName "port.json"); if (-not $pj) { continue }
      $exe = Join-Path $d.FullName $pj.exe
      $title = if ($SUPPORTED.ContainsKey($pj.id)) { $SUPPORTED[$pj.id] } elseif ($pj.title) { $pj.title } else { $d.Name }
      $state = if (Test-Path $exe) { "Ready" } else { "Missing program" }
      $add = @{ Name = $d.Name; Id = $pj.id; Dir = $d.FullName; Exe = $exe; Source = $pj.source; Built = $true }
      $seen[$d.Name] = $add
      $it = New-Object System.Windows.Forms.ListViewItem($title)
      [void]$it.SubItems.Add($pj.id); Add-VerdictCell $it (Compat-Entry $cdata $d.Name $pj.id); [void]$it.SubItems.Add($state); [void]$it.SubItems.Add([string]$pj.built)
      $it.Tag = [pscustomobject]$add
      $ban = Join-Path $d.FullName "banner.png"
      if (Test-Path $ban) {
        try { $bytes = [System.IO.File]::ReadAllBytes($ban); $ms = New-Object System.IO.MemoryStream(,$bytes); $images.Images.Add($d.Name, [System.Drawing.Image]::FromStream($ms)); $it.ImageKey = $d.Name } catch {}
      }
      [void]$list.Items.Add($it)
    }
  }
  # games queued / converting / failed (no finished program yet)
  if (Test-Path $statusDir) {
    foreach ($f in Get-ChildItem $statusDir -Filter *.json) {
      $st = Load-Json $f.FullName; if (-not $st) { continue }
      if ($seen.ContainsKey($st.name) -and $st.state -eq "built") { continue }
      if ($seen.ContainsKey($st.name)) {
        foreach ($it in $list.Items) { if ($it.Tag.Name -eq $st.name -and $st.state -ne "built") { $it.SubItems[3].Text = "Ready (" + $st.state + ")" } }
        continue
      }
      $title = if ($SUPPORTED.ContainsKey($st.id)) { $SUPPORTED[$st.id] } else { $st.name }
      $label = switch ($st.state) { "queued" { "Waiting..." } "converting" { "Converting..." } "failed" { "Failed - see log" } default { $st.state } }
      $it = New-Object System.Windows.Forms.ListViewItem($title)
      $it.ForeColor = if ($st.state -eq "failed") { [System.Drawing.Color]::FromArgb(255, 120, 120) } else { [System.Drawing.Color]::FromArgb(200, 200, 120) }
      [void]$it.SubItems.Add([string]$st.id); Add-VerdictCell $it (Compat-Entry $cdata $st.name $st.id); [void]$it.SubItems.Add($label); [void]$it.SubItems.Add([string]$st.time)
      for ($k = 1; $k -lt $it.SubItems.Count; $k++) { if ($k -ne 2) { $it.SubItems[$k].ForeColor = $it.ForeColor } }
      $it.Tag = [pscustomobject]@{ Name = $st.name; Id = $st.id; Dir = $null; Exe = $null; Source = $null; Built = $false; Message = $st.message }
      [void]$list.Items.Add($it)
    }
  }
  $list.EndUpdate()
  foreach ($it in $list.Items) { if ($it.Tag.Name -eq $sel) { $it.Selected = $true } }
  if ($top -ge 0 -and $top -lt $list.Items.Count) { try { $list.TopItem = $list.Items[$top] } catch {} }
  $busy = $script:convProc -and -not $script:convProc.HasExited
  if (-not $script:toolsOk -and $script:toolsErr) { $status.Text = "Launcher_tools.ps1 did not load: $($script:toolsErr)"; return }
  $txt = if ($busy) { "Converting... a console window shows the progress. You can keep playing other games." } elseif ($list.Items.Count -eq 0) { "No games yet - use 'Choose games...' (everything in Roms\GC), 'Add game folder...' or 'Add disc image...'." } else { "$($list.Items.Count) game(s)" }
  if ($status.Text -ne $txt) { $status.Text = $txt }
}

function Selected { if ($list.SelectedItems.Count) { return $list.SelectedItems[0].Tag } return $null }
function SelectedAll { $r = @(); foreach ($it in $list.SelectedItems) { $r += $it.Tag }; return $r }

function Start-Conversion([string[]]$paths) {
  if ($script:convProc -and -not $script:convProc.HasExited) {
    [System.Windows.Forms.MessageBox]::Show("A conversion is already running. Wait for it to finish, then add the next games.", "gc2pc") | Out-Null; return
  }
  Set-Content (Join-Path $root "queue.txt") $paths
  New-Item -ItemType Directory -Force $statusDir | Out-Null
  foreach ($p in $paths) {
    $i = Read-Id $p; $n = if (Test-Path $p -PathType Container) { Split-Path $p -Leaf } else { [System.IO.Path]::GetFileNameWithoutExtension($p) }
    @{ name = $n; id = $i.Id; state = "queued"; message = "waiting"; time = (Get-Date).ToString("yyyy-MM-dd HH:mm") } | ConvertTo-Json | Set-Content (Join-Path $statusDir "$n.json")
  }
  $script:convProc = Start-Process powershell -PassThru -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$(Join-Path $root 'Installer.ps1')`"", "-Queue")
  Refresh-List
}

function Check-Game($path) {
  $i = Read-Id $path
  if (-not $i -or -not $i.IsGC) {
    [System.Windows.Forms.MessageBox]::Show("That doesn't look like a GameCube game.`n`nPick an extracted disc folder (it contains 'sys' and 'files'; Dolphin: right-click the game > Properties > Filesystem > Extract Entire Disc) or a raw .iso / .gcm file.", "gc2pc", "OK", "Warning") | Out-Null
    return $false
  }
  return $true
}

# ------------------------------------------------------------------ actions
$play = {
  $g = Selected; if (-not $g) { return }
  if (-not $g.Built -or -not (Test-Path $g.Exe)) {
    $msg = if ($g.Message) { $g.Message } else { "not converted yet" }
    [System.Windows.Forms.MessageBox]::Show("$($g.Name) isn't ready to play: $msg", "gc2pc") | Out-Null; return
  }
  if ($script:toolsOk) { try { Apply-UniversalIfNew $g } catch {} }   # T62: universal settings for a game converted later
  Start-Process -FilePath $g.Exe -WorkingDirectory $g.Dir
  $status.Text = "Started $($g.Name).  F1 (or L1 on a controller) opens the in-game settings menu."
}
$btnPlay.Add_Click($play)
$list.Add_DoubleClick($play)

# T99z87 gc2pc_addfolderiso: "Add game folder..." finds .iso / .gcm disc images too, not only extracted discs (a folder of
# .iso files, or one folder per game with its .iso inside, as in the portable build's Roms\GC).  It looks in the chosen folder
# and 3 levels of subfolders; an extracted disc is not searched inside; the same disc (game ID + disc number) is taken once.
function Find-GamesInFolder($dir) {
  $all = New-Object System.Collections.ArrayList
  function Walk($d, $depth) {
    foreach ($f in @(Get-ChildItem -LiteralPath $d -File -ErrorAction SilentlyContinue | Where-Object { $_.Extension -in ".iso", ".gcm" })) {
      $i = Read-Id $f.FullName; if ($i -and $i.IsGC) { [void]$all.Add([pscustomobject]@{ Path = $f.FullName; Key = "$($i.Id)/$($i.Disc)"; Iso = $true }) }
    }
    if (Test-Path -LiteralPath (Join-Path $d "sys\boot.bin")) {
      $i = Read-Id $d; if ($i -and $i.IsGC) { [void]$all.Add([pscustomobject]@{ Path = $d; Key = "$($i.Id)/$($i.Disc)"; Iso = $false }) }
      return
    }
    if ($depth -le 0) { return }
    foreach ($s in Get-ChildItem -LiteralPath $d -Directory -ErrorAction SilentlyContinue) { Walk $s.FullName ($depth - 1) }
  }
  Walk $dir 3
  $out = @(); $seen = @{}
  foreach ($g in @($all | Sort-Object { -not $_.Iso })) { if (-not $seen.ContainsKey($g.Key)) { $seen[$g.Key] = $true; $out += $g.Path } }
  return @($out | Sort-Object)
}
$btnAddFolder.Add_Click({
  $dlg = New-Object System.Windows.Forms.FolderBrowserDialog
  $dlg.Description = "Pick a folder with GameCube games: .iso / .gcm disc images, or extracted discs (folders that contain 'sys' and 'files')"
  if (Test-Path $romDir) { $dlg.SelectedPath = $romDir }
  if ($dlg.ShowDialog() -ne "OK") { return }
  $p = $dlg.SelectedPath
  $games = @(Find-GamesInFolder $p)   # T99z87: disc images too
  if ($games.Count -eq 0) {
    [System.Windows.Forms.MessageBox]::Show("No GameCube games found in $p.`n`nA game is a raw .iso / .gcm disc image or an extracted disc folder (it contains 'sys' and 'files'). Compressed images (.rvz, .ciso, .gcz, .wia, .nkit) can't be read yet: in Dolphin, right-click the game > Convert File... > ISO.", "gc2pc", "OK", "Warning") | Out-Null
    return
  }
  if ($games.Count -gt 1) {
    $names = ($games | Select-Object -First 12 | ForEach-Object { [System.IO.Path]::GetFileName($_) }) -join "`n"
    if ($games.Count -gt 12) { $names += "`n... and $($games.Count - 12) more" }
    $r = [System.Windows.Forms.MessageBox]::Show("This folder contains $($games.Count) GameCube games:`n`n$names`n`nConvert all of them?", "gc2pc", "YesNo", "Question")
    if ($r -eq "Yes") { Start-Conversion $games }
    return
  }
  Start-Conversion @($games[0])
})

$btnAddIso.Add_Click({
  $dlg = New-Object System.Windows.Forms.OpenFileDialog
  $dlg.Filter = "GameCube disc image (*.iso;*.gcm)|*.iso;*.gcm|All files (*.*)|*.*"
  $dlg.Title = "Pick a GameCube disc image"
  if (Test-Path $romDir) { $dlg.InitialDirectory = $romDir }
  if ($dlg.ShowDialog() -ne "OK") { return }
  $p = $dlg.FileName
  $ext = [System.IO.Path]::GetExtension($p).ToLower()
  if ($ext -in ".rvz", ".ciso", ".gcz", ".wia", ".nkit") {
    [System.Windows.Forms.MessageBox]::Show("Compressed images can't be read yet. In Dolphin: right-click the game > Convert File... > ISO, then add that .iso.", "gc2pc") | Out-Null; return
  }
  if (Check-Game $p) { Start-Conversion @($p) }
})

$btnRebuild.Add_Click({
  $paths = @(); $missing = @()
  foreach ($g in (SelectedAll)) {
    $src = $g.Source
    if (-not $src -or -not (Test-Path $src)) { $cand = Join-Path $romDir $g.Name; if (Test-Path $cand) { $src = $cand } else { $src = $null } }
    if ($src) { $paths += $src } else { $missing += $g.Name }
  }
  if ($missing.Count) { [System.Windows.Forms.MessageBox]::Show("Can't find the original game folder for: $($missing -join ', '). Use 'Choose games...' or 'Add game folder...'.", "gc2pc") | Out-Null }
  if ($paths.Count) { Start-Conversion $paths }
})

# "Choose games...": a checklist of every game in Roms\GC (extracted folders and .iso/.gcm files); convert the ticked ones
function Find-Games {
  $found = @()
  if (-not (Test-Path $romDir)) { return $found }
  foreach ($d in Get-ChildItem $romDir -Directory) {
    $p = $null
    if (Test-Path (Join-Path $d.FullName "sys\boot.bin")) { $p = $d.FullName }
    else {
      $iso = Get-ChildItem $d.FullName -File -ErrorAction SilentlyContinue | Where-Object { $_.Extension -in ".iso", ".gcm" } | Select-Object -First 1
      if ($iso) { $p = $iso.FullName }
    }
    if (-not $p) { continue }
    $i = Read-Id $p; if (-not $i -or -not $i.IsGC) { continue }
    $done = Test-Path (Join-Path $ports "$($d.Name)\port.json")
    $found += [pscustomobject]@{ Name = $d.Name; Path = $p; Id = $i.Id; Done = $done }
  }
  foreach ($f in Get-ChildItem $romDir -File -ErrorAction SilentlyContinue | Where-Object { $_.Extension -in ".iso", ".gcm" }) {
    $i = Read-Id $f.FullName; if (-not $i -or -not $i.IsGC) { continue }
    $n = [System.IO.Path]::GetFileNameWithoutExtension($f.Name)
    $found += [pscustomobject]@{ Name = $n; Path = $f.FullName; Id = $i.Id; Done = (Test-Path (Join-Path $ports "$n\port.json")) }
  }
  return $found
}
$btnChoose.Add_Click({
  $games = Find-Games
  if (-not $games.Count) { [System.Windows.Forms.MessageBox]::Show("No games found in $romDir.`n`nPut each game there as an extracted disc folder (with 'sys' and 'files') or a .iso file, or use 'Add game folder...'.", "gc2pc") | Out-Null; return }
  $dlg = New-Object System.Windows.Forms.Form
  $dlg.Text = "Choose games to convert"; $dlg.Size = New-Object System.Drawing.Size(620, 600); $dlg.StartPosition = "CenterParent"
  $dlg.BackColor = $form.BackColor; $dlg.ForeColor = $form.ForeColor; $dlg.Font = $form.Font; $dlg.MinimumSize = New-Object System.Drawing.Size(480, 360)
  $lbl = New-Object System.Windows.Forms.Label; $lbl.Text = "Tick the games to convert ($($games.Count) found in Roms\GC). Converted games are marked."
  $lbl.AutoSize = $true; $lbl.Location = New-Object System.Drawing.Point(12, 10); $dlg.Controls.Add($lbl)
  $cl = New-Object System.Windows.Forms.CheckedListBox
  $cl.CheckOnClick = $true; $cl.Location = New-Object System.Drawing.Point(12, 36); $cl.Size = New-Object System.Drawing.Size(580, 440); $cl.Anchor = "Top,Bottom,Left,Right"
  $cl.BackColor = [System.Drawing.Color]::FromArgb(34, 34, 40); $cl.ForeColor = [System.Drawing.Color]::White; $cl.BorderStyle = "None"
  foreach ($g in $games) { [void]$cl.Items.Add(("{0}   [{1}]{2}" -f $g.Name, $g.Id, $(if ($g.Done) { "   - converted" } else { "" }))) }
  $dlg.Controls.Add($cl)
  $row = New-Object System.Windows.Forms.FlowLayoutPanel; $row.Dock = "Bottom"; $row.Height = 48; $row.Padding = New-Object System.Windows.Forms.Padding(8, 6, 8, 6)
  $dlg.Controls.Add($row)
  function Mk($t, $w) { $b = New-Object System.Windows.Forms.Button; $b.Text = $t; $b.Width = $w; $b.Height = 32; $b.FlatStyle = "Flat"; $b.FlatAppearance.BorderSize = 0; $b.BackColor = [System.Drawing.Color]::FromArgb(52, 52, 60); $b.ForeColor = [System.Drawing.Color]::White; $row.Controls.Add($b); return $b }
  $bAll = Mk "All" 60; $bNone = Mk "None" 60; $bNew = Mk "Not converted yet" 150
  $bGo = Mk "Convert" 110; $bGo.BackColor = [System.Drawing.Color]::FromArgb(88, 101, 242); $bCancel = Mk "Cancel" 90
  $bAll.Add_Click({ for ($k = 0; $k -lt $cl.Items.Count; $k++) { $cl.SetItemChecked($k, $true) } }.GetNewClosure())
  $bNone.Add_Click({ for ($k = 0; $k -lt $cl.Items.Count; $k++) { $cl.SetItemChecked($k, $false) } }.GetNewClosure())
  $bNew.Add_Click({ for ($k = 0; $k -lt $cl.Items.Count; $k++) { $cl.SetItemChecked($k, -not $games[$k].Done) } }.GetNewClosure())
  $bGo.Add_Click({ $dlg.DialogResult = "OK"; $dlg.Close() }.GetNewClosure())
  $bCancel.Add_Click({ $dlg.DialogResult = "Cancel"; $dlg.Close() }.GetNewClosure())
  if ($dlg.ShowDialog($form) -ne "OK") { return }
  $paths = @(); foreach ($k in $cl.CheckedIndices) { $paths += $games[$k].Path }
  if (-not $paths.Count) { return }
  Start-Conversion $paths
})

$btnSettings.Add_Click({
  $g = Selected; if (-not $g -or -not $g.Dir) { return }
  $ini = Join-Path $g.Dir ([System.IO.Path]::GetFileNameWithoutExtension($g.Exe) + ".ini")
  if (Test-Path $ini) { Start-Process notepad.exe $ini } else { [System.Windows.Forms.MessageBox]::Show("No settings file yet - start the game once.", "gc2pc") | Out-Null }
})
$btnFolder.Add_Click({ $g = Selected; if ($g -and $g.Dir) { Start-Process explorer.exe $g.Dir } elseif (Test-Path $ports) { Start-Process explorer.exe $ports } })
$btnTextures.Add_Click({
  $g = Selected; $t = Join-Path $root "TexturePacks"
  if ($g -and $g.Id) { $t = Join-Path $t $g.Id }
  New-Item -ItemType Directory -Force $t | Out-Null; Start-Process explorer.exe $t
})
$btnLog.Add_Click({
  $l = Join-Path $root "installer.log"
  $g = Selected
  if ($g -and $g.Dir -and (Test-Path (Join-Path $g.Dir ([System.IO.Path]::GetFileNameWithoutExtension($g.Exe) + ".log")))) {
    $r = [System.Windows.Forms.MessageBox]::Show("Open the game's own log (Yes) or the conversion log (No)?", "gc2pc", "YesNoCancel", "Question")
    if ($r -eq "Yes") { Start-Process notepad.exe (Join-Path $g.Dir ([System.IO.Path]::GetFileNameWithoutExtension($g.Exe) + ".log")); return }
    if ($r -eq "Cancel") { return }
  }
  if (Test-Path $l) { Start-Process notepad.exe $l } else { [System.Windows.Forms.MessageBox]::Show("No conversion has run yet.", "gc2pc") | Out-Null }
})
$btnRemove.Add_Click({
  $g = Selected; if (-not $g) { return }
  $r = [System.Windows.Forms.MessageBox]::Show("Remove $($g.Name) from the list?`n`nThis deletes the converted program (your original game files and your saves folders are kept).", "gc2pc", "YesNo", "Warning")
  if ($r -ne "Yes") { return }
  if ($g.Dir -and (Test-Path $g.Dir)) { Get-ChildItem $g.Dir -Exclude "saves", "saves_slotB" | Remove-Item -Recurse -Force -ErrorAction SilentlyContinue; Remove-Item (Join-Path $g.Dir "port.json") -ErrorAction SilentlyContinue }
  if ($g.Dir -and (Test-Path $g.Dir) -and -not (Get-ChildItem $g.Dir)) { Remove-Item $g.Dir -Force }
  Remove-Item (Join-Path $statusDir "$($g.Name).json") -ErrorAction SilentlyContinue
  Remove-Item (Join-Path $root "Play - $($g.Name).bat") -ErrorAction SilentlyContinue
  Refresh-List
})

# ------------------------------------------------------------------ compatibility tab
$grid = New-Object System.Windows.Forms.DataGridView
$grid.Dock = "Fill"; $grid.AllowUserToAddRows = $false; $grid.AllowUserToDeleteRows = $false; $grid.RowHeadersVisible = $false
$grid.BackgroundColor = $list.BackColor; $grid.BorderStyle = "None"; $grid.EnableHeadersVisualStyles = $false
$grid.ColumnHeadersDefaultCellStyle.BackColor = [System.Drawing.Color]::FromArgb(44, 44, 52)
$grid.ColumnHeadersDefaultCellStyle.ForeColor = [System.Drawing.Color]::White
$grid.DefaultCellStyle.BackColor = $list.BackColor; $grid.DefaultCellStyle.ForeColor = [System.Drawing.Color]::White
$grid.DefaultCellStyle.SelectionBackColor = [System.Drawing.Color]::FromArgb(60, 90, 140)
$grid.GridColor = [System.Drawing.Color]::FromArgb(60, 60, 70)
$grid.AutoSizeRowsMode = "AllCells"
function Add-TextCol($name, $w, $ro) { $c = New-Object System.Windows.Forms.DataGridViewTextBoxColumn; $c.Name = $name; $c.HeaderText = $name; $c.Width = $w; $c.ReadOnly = $ro; [void]$grid.Columns.Add($c) }
function Add-PickCol($name, $hdr, $items, $w) {
  $c = New-Object System.Windows.Forms.DataGridViewComboBoxColumn; $c.Name = $name; $c.HeaderText = $(if ($hdr) { $hdr } else { $name }); $c.Width = $(if ($w) { $w } elseif ($hdr) { 96 } else { 78 })
  if (-not $items) { $items = @("", "Yes", "Partial", "No") }
  $c.FlatStyle = "Flat"; [void]$c.Items.AddRange($items); [void]$grid.Columns.Add($c)
}
Add-TextCol "Game" 220 $true; Add-TextCol "ID" 62 $true; Add-TextCol "Last run (from its log)" 260 $true
foreach ($n in @("Boots", "Graphics", "Audio", "Menu", "Gameplay")) { Add-PickCol $n }
Add-PickCol "Widescreen48" "48:9 widescreen"   # your own test of the 48:9 aspect option (Yes / Partial / No); not part of the verdict
# T65: did this build make the game worse than the last run?  Yes / Same as last run / No (better).  Not part of the verdict.
$REGR_ITEMS = @("", "Yes", "Same as last run", "No")
Add-PickCol "Regression" "Regression" $REGR_ITEMS 120
Add-TextCol "Notes" 260 $false; Add-TextCol "Result" 100 $true; Add-TextCol "This build" 80 $true; Add-TextCol "Checked" 150 $true; Add-TextCol "Tested" 120 $true
# T99z53: DLSS columns on the same sheet (not part of the verdict).  They are added after the others (so each row's values keep
# their order) and moved next to "48:9 widescreen" for display.  Saved in compatibility.json as the game's "Dlss" entry.
$DLSS_PERF = @("", "Full speed", "Small drops", "Big drops", "Unplayable", "Doesn't work")
$DLSS_PICKS = @("Dlss", "Neural")
# T99z56: the two frame-rate columns are picks too (the tester: Perfect / Playable / Bad); the "Frame generation" column is gone
$FPS_RATE = @("", "Perfect", "Playable", "Bad")
$DLSS_TEXT = @("FpsNormal", "FpsFG")
Add-PickCol "Dlss" "DLSS only" $DLSS_PERF 100; Add-PickCol "Neural" "Neural rendering" $DLSS_PERF 110
Add-PickCol "FpsNormal" "FPS (normal)" $FPS_RATE 100; Add-PickCol "FpsFG" "FPS (frame gen)" $FPS_RATE 110
Add-TextCol "DlssRun" 230 $true; $grid.Columns["DlssRun"].HeaderText = "DLSS last run (from its log)"
Add-TextCol "DlssSettings" 230 $true; $grid.Columns["DlssSettings"].HeaderText = "DLSS settings (from its .ini)"
$di = $grid.Columns["Widescreen48"].DisplayIndex
foreach ($n in ($DLSS_PICKS + $DLSS_TEXT)) { $di++; $grid.Columns[$n].DisplayIndex = $di }
$grid.Columns["Game"].Frozen = $true
$tabCompat.Controls.Add($grid)
$compatBar = New-Object System.Windows.Forms.FlowLayoutPanel; $compatBar.Dock = "Bottom"; $compatBar.Height = 34; $tabCompat.Controls.Add($compatBar)
$btnCompatRefresh = New-Object System.Windows.Forms.Button; $btnCompatRefresh.Text = "Re-read logs"; $btnCompatRefresh.Width = 120; $btnCompatRefresh.FlatStyle = "Flat"; $compatBar.Controls.Add($btnCompatRefresh)
$btnCompatClear = New-Object System.Windows.Forms.Button; $btnCompatClear.Text = "Clear marks"; $btnCompatClear.Width = 120; $btnCompatClear.FlatStyle = "Flat"; $compatBar.Controls.Add($btnCompatClear)
$btnNoChange = New-Object System.Windows.Forms.Button; $btnNoChange.Text = "No change"; $btnNoChange.Width = 120; $btnNoChange.FlatStyle = "Flat"; $compatBar.Controls.Add($btnNoChange)
$btnCompatPlay = New-Object System.Windows.Forms.Button; $btnCompatPlay.Text = "Play"; $btnCompatPlay.Width = 90; $btnCompatPlay.FlatStyle = "Flat"; $compatBar.Controls.Add($btnCompatPlay)
$btnUndo = New-Object System.Windows.Forms.Button; $btnUndo.Text = "Undo"; $btnUndo.Width = 90; $btnUndo.FlatStyle = "Flat"; $btnUndo.Enabled = $false; $compatBar.Controls.Add($btnUndo)
$lblCompat = New-Object System.Windows.Forms.Label; $lblCompat.AutoSize = $true; $lblCompat.Margin = New-Object System.Windows.Forms.Padding(8, 8, 0, 0)
$lblCompat.Text = "Saved as you change them. 'Clear marks' starts a new round of testing (each game keeps its last result). 'No change' (select one or more games) = plays the same as the last build: its marks come back and Regression is set to 'Same as last run'. 'Undo' takes back the last change."; $compatBar.Controls.Add($lblCompat)

# what the game's own log says about its last run
function Get-RunResult($dir, $exe) {
  $log = Join-Path $dir ([System.IO.Path]::GetFileNameWithoutExtension($exe) + ".log")
  if (-not (Test-Path $log)) { return @("Not run yet", "") }
  $when = (Get-Item $log).LastWriteTime.ToString("yyyy-MM-dd HH:mm")
  $t = [System.IO.File]::ReadAllText($log)
  $frames = 0; $m = [regex]::Matches($t, "\[frame (\d+)\] draws"); if ($m.Count) { $frames = [int]$m[$m.Count - 1].Groups[1].Value }
  $fps = ""; $tm = [regex]::Matches($t, "interval avg ([\d.]+) ms"); if ($tm.Count) { $ms = [double]$tm[$tm.Count - 1].Groups[1].Value; if ($ms -gt 0) { $fps = ", ~{0:N0} fps" -f (1000 / $ms) } }
  if ($t -match "no function at guest address (0x[0-9a-f]+)") { return @("Crash: jumped to missing code $($Matches[1]) after $frames frames", $when) }
  if ($t -match "unimplemented host function: (\S+)") { return @("Crash: needs host function $($Matches[1])", $when) }
  if ($t -match "trap at (0x[0-9a-f]+): ([^\r\n]+)") { return @("Crash: $($Matches[2]) at $($Matches[1])", $when) }
  if ($t -match "\[abort\]") { return @("Crash after $frames frames", $when) }
  $h = $t.LastIndexOf("*** HANG"); $lf = $(if ($m.Count) { $m[$m.Count - 1].Index } else { -1 })
  if ($h -ge 0 -and $h -gt $lf) { return @("Stopped responding after $frames frames$fps", $when) }   # (a hang it recovered from - a pause - doesn't count)
  if ($frames -le 1) { return @("No picture (0 frames)", $when) }
  return @("Ran $frames frames$fps", $when)
}
$script:compatLoading = $false
# "This build": was the game marked (or "No change") after its current exe was built?  Yes / No (not tested on this build)
function Tested-OnBuild($checked, $exe) {
  if (-not $checked -or -not (Test-Path $exe)) { return "No" }
  $m = [regex]::Match($checked, '(\d{4}-\d{2}-\d{2} \d{2}:\d{2})'); if (-not $m.Success) { return "No" }
  try { $t = [datetime]::ParseExact($m.Groups[1].Value, "yyyy-MM-dd HH:mm", $null) } catch { return "No" }
  if ($t -ge (Get-Item $exe).LastWriteTime.AddMinutes(-1)) { return "Yes" } else { return "No" }
}
function Paint-Regr($row) {   # T65: a regression in red, better in green
  $v = [string]$row.Cells["Regression"].Value
  $row.Cells["Regression"].Style.ForeColor = $(if ($v -eq "Yes") { [System.Drawing.Color]::FromArgb(255, 130, 130) } elseif ($v -eq "No") { [System.Drawing.Color]::FromArgb(140, 220, 140) } else { [System.Drawing.Color]::White })
}
function Paint-Build($row) {
  $row.Cells["This build"].Style.ForeColor = $(if ($row.Cells["This build"].Value -eq "Yes") { [System.Drawing.Color]::FromArgb(140, 220, 140) } else { [System.Drawing.Color]::FromArgb(255, 130, 130) })
}
function Load-Compat { $j = Load-Json $compatFile; if ($j) { return $j } return [pscustomobject]@{} }
# T99z53: the DLSS columns' two read-only cells, from the game's log and .ini
function Get-IniMap($path) { $m = @{}; if (Test-Path $path) { foreach ($l in Get-Content $path) { $i = $l.IndexOf("="); if ($i -gt 0 -and -not $l.TrimStart().StartsWith(";")) { $m[$l.Substring(0, $i).Trim().ToLower()] = $l.Substring($i + 1).Trim() } } }; return $m }
function Get-DlssRun($dir, $exe) {
  $log = Join-Path $dir ([System.IO.Path]::GetFileNameWithoutExtension($exe) + ".log")
  if (-not (Test-Path $log)) { return "Not run yet" }
  $t = [System.IO.File]::ReadAllText($log); $r = (Get-RunResult $dir $exe)[0]
  $parts = @()
  if ($t -match "\[dlss\] T99z\d+: ReShade loaded") { $parts += "DLSS on" } elseif ($t -match "\[dlss\] T99z\d+: DLSS is on in the settings, but") { $parts += "DLSS files missing" } elseif ($t -match "\[dlss\] T99z\d+: ReShade64.dll could not be loaded") { $parts += "ReShade failed" } else { $parts += "DLSS off" }
  $nr = [regex]::Matches($t, "\[dlss\] T99z\d+: F1: neural rendering (on|off)"); if ($nr.Count) { $parts += "NR " + $nr[$nr.Count - 1].Groups[1].Value + " (F1)" } elseif ($t -match "\[dlss\] T99z\d+: ReShade loaded \(DLSS 5 on, neural rendering (on|off)") { $parts += "NR " + $Matches[1] }
  # T99z57: gc2pc's own frame generation logs a line every 10 s while it is on
  if ($t -match "gc2pc frame generation, last 10 s: \d+ game frames \+ [1-9]\d* in-between") { $parts += "FG on" } elseif ($t -match "gc2pc frame generation: the shaders could not be created") { $parts += "FG failed" } elseif ($t -match "gc2pc frame generation, last 10 s:") { $parts += "FG paused" }
  return (($parts -join ", ") + " - " + $r)
}
function Get-DlssSettings($dir, $exe) {
  $m = Get-IniMap (Join-Path $dir ([System.IO.Path]::GetFileNameWithoutExtension($exe) + ".ini"))
  if ($m["dlss"] -ne "1") { $s = "DLSS off" } else {
    $s = "DLSS on, lighting " + $(if ($m["dlss_neural"] -eq "1") { $(if ($m["dlss_style"]) { $m["dlss_style"] } else { "default" }) } else { "off" })
    if ($m["dlss_work_resolution"] -and $m["dlss_work_resolution"] -ne "100") { $s += ", " + $m["dlss_work_resolution"] + "%" }
  }
  if ($m["frame_gen"] -eq "1") { $s += ", FG on" }
  if ($m["aspect"]) { $s += ", " + $m["aspect"] }
  return $s
}
function Paint-Dlss($row) {   # T99z53: Full speed green, Small drops yellow, worse red; the log column green when DLSS ran
  foreach ($n in ($DLSS_PICKS + $DLSS_TEXT)) {
    $v = [string]$row.Cells[$n].Value
    $row.Cells[$n].Style.ForeColor = $(if ($v -eq "Full speed" -or $v -eq "Perfect") { [System.Drawing.Color]::FromArgb(140, 220, 140) } elseif ($v -eq "Small drops" -or $v -eq "Playable") { [System.Drawing.Color]::FromArgb(220, 200, 120) } elseif ($v) { [System.Drawing.Color]::FromArgb(255, 130, 130) } else { [System.Drawing.Color]::White })
  }
  $r = [string]$row.Cells["DlssRun"].Value
  $row.Cells["DlssRun"].Style.ForeColor = $(if ($r -like "DLSS on*" -and $r -notlike "*Crash*") { [System.Drawing.Color]::FromArgb(140, 220, 140) } elseif ($r -like "*failed*" -or $r -like "*missing*" -or $r -like "*Crash*") { [System.Drawing.Color]::FromArgb(255, 130, 130) } else { [System.Drawing.Color]::FromArgb(200, 200, 200) })
}

function Refresh-Compat {
  $script:compatLoading = $true
  $gTop = $grid.FirstDisplayedScrollingRowIndex; $gLeft = $grid.HorizontalScrollingOffset   # keep the scroll position
  $gCur = $null; if ($grid.CurrentCell) { $gCur = @($grid.CurrentCell.RowIndex, $grid.CurrentCell.ColumnIndex) }
  $data = Load-Compat; $grid.Rows.Clear()
  if (Test-Path $ports) {
    foreach ($d in Get-ChildItem $ports -Directory | Sort-Object Name) {
      $pj = Load-Json (Join-Path $d.FullName "port.json"); if (-not $pj) { continue }
      $r = Get-RunResult $d.FullName $pj.exe
      $e = Compat-Entry $data $d.Name $pj.id
      $vals = @($d.Name, $pj.id, $r[0])
      foreach ($n in @("Boots", "Graphics", "Audio", "Menu", "Gameplay", "Widescreen48")) { $vals += $(if ($e -and $e.$n) { [string]$e.$n } else { "" }) }
      $rg = $(if ($e -and $e.Regression) { [string]$e.Regression } else { "" }); if ($REGR_ITEMS -notcontains $rg) { $rg = "" }; $vals += $rg
      $vals += $(if ($e -and $e.Notes) { [string]$e.Notes } else { "" })
      $vd = Get-Verdict $e; $vals += $(if ($vd -eq "Working 100%") { "Working" } elseif ($vd) { $vd } else { "" })
      $chk = $(if ($e -and $e.Checked) { [string]$e.Checked } else { "" })
      $vals += (Tested-OnBuild $chk (Join-Path $d.FullName $pj.exe))
      $vals += $chk; $vals += $r[1]
      foreach ($n in ($DLSS_PICKS + $DLSS_TEXT + @("DlssRun", "DlssSettings"))) { $vals += "" }   # T99z53: filled below, by name
      $i = $grid.Rows.Add($vals)
      $x = $(if ($e -and $e.Dlss) { $e.Dlss } else { $null })
      foreach ($n in $DLSS_PICKS) { $v = $(if ($x -and $x.$n) { [string]$x.$n } else { "" }); if ($DLSS_PERF -notcontains $v) { $v = "" }; $grid.Rows[$i].Cells[$n].Value = $v }
      foreach ($n in $DLSS_TEXT) { $v = $(if ($x -and $x.$n) { [string]$x.$n } else { "" }); if ($FPS_RATE -notcontains $v) { $v = "" }; $grid.Rows[$i].Cells[$n].Value = $v }
      $grid.Rows[$i].Cells["DlssRun"].Value = Get-DlssRun $d.FullName $pj.exe; $grid.Rows[$i].Cells["DlssSettings"].Value = Get-DlssSettings $d.FullName $pj.exe
      $prev = @{}; if ($e -and $e.Previous) { foreach ($n in $PICKS) { $prev[$n] = [string]$e.Previous.$n } }
      $row = $grid.Rows[$i]; $row.Tag = @{ Verdict = $vd; Prev = $prev }
      $row.Cells["Result"].Style.ForeColor = Verdict-Color $vd
      Paint-Build $row; Paint-Regr $row; Paint-Dlss $row
      $row.Cells[2].Style.ForeColor = if ($r[0] -like "Crash*" -or $r[0] -like "Stopped*") { [System.Drawing.Color]::FromArgb(255, 130, 130) } elseif ($r[0] -like "Ran*") { [System.Drawing.Color]::FromArgb(140, 220, 140) } else { [System.Drawing.Color]::FromArgb(220, 200, 120) }
    }
  }
  try {
    if ($gCur -and $gCur[0] -lt $grid.Rows.Count) { $grid.CurrentCell = $grid.Rows[$gCur[0]].Cells[$gCur[1]] }
    if ($gTop -ge 0 -and $gTop -lt $grid.Rows.Count) { $grid.FirstDisplayedScrollingRowIndex = $gTop }
    $grid.HorizontalScrollingOffset = $gLeft
  } catch {}
  $script:compatLoading = $false
}
function Save-Compat {
  if ($script:compatLoading) { return }
  $data = @{}
  $old = Load-Compat; foreach ($p in $old.PSObject.Properties) { $data[$p.Name] = $p.Value }
  foreach ($row in $grid.Rows) {
    $id = [string]$row.Cells["ID"].Value; $name = [string]$row.Cells["Game"].Value; if (-not $name) { continue }
    $e = [ordered]@{ Game = $name; ID = $id }
    foreach ($n in @("Boots", "Graphics", "Audio", "Menu", "Gameplay", "Widescreen48", "Regression", "Notes")) { $e[$n] = [string]$row.Cells[$n].Value }
    $e["LastRun"] = [string]$row.Cells[2].Value
    $e["Checked"] = [string]$row.Cells["Checked"].Value
    if (-not $row.Tag) { $row.Tag = @{ Verdict = ""; Prev = @{} } }
    $e["Verdict"] = [string]$row.Tag.Verdict                                   # the last verdict...
    $now = Get-Verdict ([pscustomobject]$e); if ($now) { $e["Verdict"] = $now }   # ...replaced once you mark the game again
    $row.Tag.Verdict = $e["Verdict"]
    $e["Previous"] = $row.Tag.Prev                                    # the marks before the last "Clear marks" (for "No change")
    $dl = [ordered]@{}   # T99z53: the DLSS columns
    foreach ($k in @($name, $id)) { if ($k -and $data.ContainsKey($k) -and $data[$k].Dlss) { foreach ($p in $data[$k].Dlss.PSObject.Properties) { $dl[$p.Name] = $p.Value }; break } }
    foreach ($n in ($DLSS_PICKS + $DLSS_TEXT)) { $dl[$n] = [string]$row.Cells[$n].Value }
    if (@($dl.Values | Where-Object { $_ }).Count) { $e["Dlss"] = $dl }
    $row.Cells["Result"].Value = $(if ($e["Verdict"] -eq "Working 100%") { "Working" } else { $e["Verdict"] }); $row.Cells["Result"].Style.ForeColor = Verdict-Color $e["Verdict"]
    $data[$name] = $e
    if ($id -and $data.ContainsKey($id) -and $id -ne $name) { $data.Remove($id) }   # (old files keyed the entry by ID)
  }
  try { $data | ConvertTo-Json -Depth 4 | Set-Content -Encoding UTF8 $compatFile } catch {}
}
$grid.Add_CurrentCellDirtyStateChanged({ if ($grid.IsCurrentCellDirty) { $grid.CommitEdit("CurrentCellChange") | Out-Null } })
# Undo: the sheet as it was before each change (a mark, a note, "No change", "Clear marks"); Undo puts the last one back
$script:undo = New-Object System.Collections.ArrayList
$UNDO_COLS = $PICKS + @("Widescreen48", "Regression", "Notes", "Checked", "This build") + $DLSS_PICKS + $DLSS_TEXT
function Push-Undo {
  $snap = @{}
  foreach ($row in $grid.Rows) {
    $name = [string]$row.Cells["Game"].Value; if (-not $name) { continue }
    $vals = @{}; foreach ($n in $UNDO_COLS) { $vals[$n] = [string]$row.Cells[$n].Value }
    $tag = $row.Tag; $prev = @{}; $vd = ""
    if ($tag) { $vd = [string]$tag.Verdict; if ($tag.Prev) { foreach ($k in $tag.Prev.Keys) { $prev[$k] = $tag.Prev[$k] } } }
    $snap[$name] = @{ Vals = $vals; Verdict = $vd; Prev = $prev }
  }
  [void]$script:undo.Add($snap)
  while ($script:undo.Count -gt 50) { $script:undo.RemoveAt(0) }
  $btnUndo.Enabled = $true
}
# "Play": start the highlighted game (its converted exe in Ports\<game>)
$btnCompatPlay.Add_Click({
  $row = $grid.CurrentRow; if (-not $row) { return }
  $dir = Join-Path $ports ([string]$row.Cells["Game"].Value); $pj = Load-Json (Join-Path $dir "port.json")
  $exe = $(if ($pj) { Join-Path $dir $pj.exe } else { "" })
  if ($exe -and (Test-Path $exe)) { if ($script:toolsOk) { try { Apply-UniversalIfNew ([pscustomobject]@{ Dir = $dir; Exe = $exe }) } catch {} }; Start-Process -FilePath $exe -WorkingDirectory $dir } else { [System.Windows.Forms.MessageBox]::Show("This game has not been converted yet.", "gc2pc") | Out-Null }
})
$grid.Add_CellBeginEdit({ if (-not $script:compatLoading) { Push-Undo } })
$btnUndo.Add_Click({
  if (-not $script:undo.Count) { return }
  $snap = $script:undo[$script:undo.Count - 1]; $script:undo.RemoveAt($script:undo.Count - 1)
  $grid.CancelEdit() | Out-Null; $grid.EndEdit() | Out-Null
  $script:compatLoading = $true
  foreach ($row in $grid.Rows) {
    $name = [string]$row.Cells["Game"].Value; if (-not $snap.ContainsKey($name)) { continue }
    $s = $snap[$name]
    foreach ($n in $UNDO_COLS) { $row.Cells[$n].Value = $s.Vals[$n] }; Paint-Regr $row; Paint-Dlss $row
    $row.Tag = @{ Verdict = $s.Verdict; Prev = $s.Prev }
  }
  $script:compatLoading = $false
  Save-Compat
  $btnUndo.Enabled = $script:undo.Count -gt 0
})
$grid.Add_CellValueChanged({
  param($s, $ev)
  if (-not $script:compatLoading -and $ev.RowIndex -ge 0 -and $PICKS -contains $grid.Columns[$ev.ColumnIndex].Name) {
    $script:compatLoading = $true; $grid.Rows[$ev.RowIndex].Cells["Checked"].Value = "Marked " + (Get-Date).ToString("yyyy-MM-dd HH:mm"); $grid.Rows[$ev.RowIndex].Cells["This build"].Value = "Yes"; Paint-Build $grid.Rows[$ev.RowIndex]; $script:compatLoading = $false
  }
  if (-not $script:compatLoading -and $ev.RowIndex -ge 0 -and $grid.Columns[$ev.ColumnIndex].Name -eq "Regression") { Paint-Regr $grid.Rows[$ev.RowIndex] }
  if (-not $script:compatLoading -and $ev.RowIndex -ge 0 -and ($DLSS_PICKS + $DLSS_TEXT) -contains $grid.Columns[$ev.ColumnIndex].Name) { Paint-Dlss $grid.Rows[$ev.RowIndex] }   # T99z53/z56
  Save-Compat
})
$btnCompatRefresh.Add_Click({ Refresh-Compat })
$btnCompatClear.Add_Click({
  $ok = [System.Windows.Forms.MessageBox]::Show("Clear Boots, Graphics, Audio, Menu, Gameplay and Regression for every game?`n`nNotes stay, and each game keeps its last result on the Games tab until you mark it again.", "Clear marks", "YesNo", "Question")
  if ($ok -ne "Yes") { return }
  Push-Undo
  $script:compatLoading = $true
  foreach ($row in $grid.Rows) {
    $cur = @{}; foreach ($n in $PICKS) { $cur[$n] = [string]$row.Cells[$n].Value }
    if (@($PICKS | Where-Object { $cur[$_] }).Count) { if (-not $row.Tag) { $row.Tag = @{ Verdict = ""; Prev = @{} } }; $row.Tag.Prev = $cur }   # remembered for "No change"
    foreach ($n in $PICKS) { $row.Cells[$n].Value = "" }
    $row.Cells["Regression"].Value = ""; Paint-Regr $row   # T65: a new round of testing
    $row.Cells["Checked"].Value = ""; $row.Cells["This build"].Value = "No"; Paint-Build $row
  }
  $script:compatLoading = $false
  Save-Compat
})
# "No change": the selected games play the same as with the previous build - their marks from before "Clear marks" come back
$btnNoChange.Add_Click({
  $rows = @{}; foreach ($cell in $grid.SelectedCells) { $rows[$cell.RowIndex] = $grid.Rows[$cell.RowIndex] }
  if (-not $rows.Count) { [System.Windows.Forms.MessageBox]::Show("Select the game(s) that play the same as before, then press 'No change'.", "No change") | Out-Null; return }
  Push-Undo
  $script:compatLoading = $true
  foreach ($row in $rows.Values) {
    $prev = if ($row.Tag) { $row.Tag.Prev } else { $null }
    $empty = @($PICKS | Where-Object { [string]$row.Cells[$_].Value }).Count -eq 0
    if ($empty -and $prev) { foreach ($n in $PICKS) { $row.Cells[$n].Value = [string]$prev[$n] } }
    $row.Cells["Regression"].Value = "Same as last run"; Paint-Regr $row   # T65: plays the same as the last build
    $row.Cells["Checked"].Value = "No change " + (Get-Date).ToString("yyyy-MM-dd HH:mm"); $row.Cells["This build"].Value = "Yes"; Paint-Build $row
  }
  $script:compatLoading = $false
  Save-Compat
})
$tabs.Add_SelectedIndexChanged({ if ($tabs.SelectedTab -eq $tabCompat) { Refresh-Compat } else { Refresh-List } })

# refresh while a conversion runs
$timer = New-Object System.Windows.Forms.Timer
$timer.Interval = 3000
# Only rebuild the game list when something changed (a conversion running, a status file or a port written) and the
# Games tab is showing.  Rebuilding every tick threw the list (and the window's layout) back to the top while scrolling.
$script:listSig = ""
function List-Signature {
  $sig = ""
  if (Test-Path $statusDir) { foreach ($f in Get-ChildItem $statusDir -Filter *.json) { $sig += $f.Name + $f.LastWriteTimeUtc.Ticks } }
  if (Test-Path $ports) { foreach ($d in Get-ChildItem $ports -Directory) { $pj = Join-Path $d.FullName "port.json"; if (Test-Path $pj) { $sig += $d.Name + (Get-Item $pj).LastWriteTimeUtc.Ticks } } }
  return $sig
}
$timer.Add_Tick({
  if ($tabs.SelectedTab -ne $tabGames) { return }
  $sig = List-Signature
  if ($sig -ne $script:listSig) { $script:listSig = $sig; Refresh-List }
})
$timer.Start()

$form.Add_Shown({ Refresh-List; $form.Activate() })
[void]$form.ShowDialog()
$timer.Stop()
