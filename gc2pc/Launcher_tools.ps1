<#
 gc2pc launcher tools (T62): "Universal settings" and "Memory cards".
 Dot-sourced by Launcher.ps1; if this file fails to load, the launcher still works without these two buttons.

 Universal settings: the in-game F1 menu's settings, set once for every converted game (written into each game's .ini).
   The choice is kept in universal_settings.ini next to the launcher; a game converted later gets it the first time
   you press Play.  Per-game paths (game_dir, image, texture_pack) are never touched.

 Memory cards: slot A is the game's own "saves" folder (one .gci file per save).  Slot B is a Dolphin memory card
   (MemoryCardA.USA.raw / .gcp) or a folder of .gci files, set with card_b= in the game's .ini.  The game sees slot B as
   a second card; the Dolphin card file itself is only read.  "Copy to slot A" copies saves from slot B into the game's
   saves folder.
#>

$script:uniFile = Join-Path $root "universal_settings.ini"
$script:dlssSetupPs1 = Join-Path $root "DLSS_Setup.ps1"   # T99z90 gc2pc_dlsssetup: the "DLSS Setup..." button
$script:UNI_SKIP = @("game_dir", "image", "texture_pack")

function Get-GameIni($g) {
  if (-not $g -or -not $g.Dir -or -not $g.Exe) { return $null }
  return (Join-Path $g.Dir ([System.IO.Path]::GetFileNameWithoutExtension($g.Exe) + ".ini"))
}

# key -> value, in file order, plus the comment lines just above each key (shown as help)
function Read-IniPairs($path) {
  $r = New-Object System.Collections.Specialized.OrderedDictionary
  $help = @{}
  if (-not $path -or -not (Test-Path $path)) { return @($r, $help) }
  $note = ""
  foreach ($line in [System.IO.File]::ReadAllLines($path)) {
    $t = $line.Trim()
    if ($t -eq "") { $note = ""; continue }
    if ($t.StartsWith(";") -or $t.StartsWith("#")) { $c = $t.TrimStart(";", "#", " ", "-").Trim(); if ($c -and -not $c.EndsWith("---")) { $note = $c }; continue }
    $eq = $t.IndexOf("="); if ($eq -lt 1) { continue }
    $k = $t.Substring(0, $eq).Trim().ToLower(); $v = $t.Substring($eq + 1).Trim()
    if (-not $r.Contains($k)) { $r[$k] = $v; if ($note) { $help[$k] = $note } }
  }
  return @($r, $help)
}

# set key=value in an .ini (the first "key=" line; added at the end when missing).  Written without a byte-order mark.
function Set-IniValues($path, $pairs) {
  if (-not (Test-Path $path)) { return $false }
  $lines = New-Object System.Collections.ArrayList
  foreach ($l in [System.IO.File]::ReadAllLines($path)) { [void]$lines.Add($l) }
  foreach ($k in $pairs.Keys) {
    $done = $false
    for ($i = 0; $i -lt $lines.Count; $i++) {
      $t = ([string]$lines[$i]).Trim()
      if ($t.StartsWith(";") -or $t.StartsWith("#")) { continue }
      $eq = $t.IndexOf("="); if ($eq -lt 1) { continue }
      if ($t.Substring(0, $eq).Trim().ToLower() -eq $k) { $lines[$i] = "$k=$($pairs[$k])"; $done = $true; break }
    }
    if (-not $done) { [void]$lines.Add("$k=$($pairs[$k])") }
  }
  [System.IO.File]::WriteAllLines($path, [string[]]$lines.ToArray())
  return $true
}

function Get-PortList {
  $r = @()
  if (-not (Test-Path $ports)) { return $r }
  foreach ($d in Get-ChildItem $ports -Directory) {
    $pj = Load-Json (Join-Path $d.FullName "port.json"); if (-not $pj) { continue }
    $r += [pscustomobject]@{ Name = $d.Name; Id = $pj.id; Dir = $d.FullName; Exe = (Join-Path $d.FullName $pj.exe) }
  }
  return $r
}

function Apply-Universal($g) {
  $ini = Get-GameIni $g; if (-not $ini -or -not (Test-Path $ini) -or -not (Test-Path $script:uniFile)) { return $false }
  $u = (Read-IniPairs $script:uniFile)[0]; if (-not $u.Count) { return $false }
  $pairs = New-Object System.Collections.Specialized.OrderedDictionary
  foreach ($k in $u.Keys) { if ($script:UNI_SKIP -notcontains $k) { $pairs[$k] = $u[$k] } }
  $ok = Set-IniValues $ini $pairs
  if ($ok) { Set-Content (Join-Path $g.Dir "universal.stamp") ((Get-Item $script:uniFile).LastWriteTimeUtc.Ticks) }
  return $ok
}
# Play: a game that has not had the current universal settings yet (converted later, or the settings changed) gets them now
function Apply-UniversalIfNew($g) {
  if (-not (Test-Path $script:uniFile) -or -not $g -or -not $g.Dir) { return }
  $st = Join-Path $g.Dir "universal.stamp"; $want = [string](Get-Item $script:uniFile).LastWriteTimeUtc.Ticks
  if ((Test-Path $st) -and ((Get-Content $st -Raw).Trim() -eq $want)) { return }
  [void](Apply-Universal $g)
}

# The settings of the in-game F1 menu, as the launcher offers them: label, then each choice with the .ini keys it sets.
function Get-F1Rows($kbFrom) {
  $r = New-Object System.Collections.ArrayList
  function Row($label, $opts) { [void]$r.Add([pscustomobject]@{ Label = $label; Options = $opts }) }
  function Opt($text, $pairs) { return [pscustomobject]@{ Text = $text; Pairs = $pairs } }
  $onoff = { param($k) @((Opt "On" @{ $k = "1" }), (Opt "Off" @{ $k = "0" })) }
  Row "Resolution" @((Opt "Native (window size)" @{ render_scale = "0" }), (Opt "1x  (480 p tall)" @{ render_scale = "1" }), (Opt "2x  (960 p tall)" @{ render_scale = "2" }),
                    (Opt "3x  (1440 p tall)" @{ render_scale = "3" }), (Opt "4x  (1920 p tall)" @{ render_scale = "4" }), (Opt "6x  (2880 p tall)" @{ render_scale = "6" }), (Opt "8x  (3840 p tall)" @{ render_scale = "8" }))
  Row "Aspect ratio" @((Opt "Auto (fit window)" @{ aspect = "auto" }), (Opt "4:3 (original)" @{ aspect = "4:3" }), (Opt "16:9" @{ aspect = "16:9" }), (Opt "21:9" @{ aspect = "21:9" }),
                      (Opt "48:9" @{ aspect = "48:9" }), (Opt "Stretch 4:3 to window" @{ aspect = "stretch" }))
  Row "Frame rate" @((Opt "60 fps" @{ fps = "60" }), (Opt "30 fps (original cap)" @{ fps = "30" }))
  $sp = @(); foreach ($v in @(0.5, 0.75, 1, 1.25, 1.5, 2, 3)) { $sp += (Opt ("{0}%" -f [int]($v * 100)) @{ speed = ([string]$v).Replace(",", ".") }) }; Row "Game speed" $sp
  Row "Fullscreen" (& $onoff "fullscreen")
  Row "HD textures" (& $onoff "texture_pack_enabled")
  $vo = @(); for ($v = 100; $v -ge 0; $v -= 10) { $vo += (Opt "$v%" @{ volume = "$v" }) }; Row "Volume" $vo
  Row "Audio output" @((Opt "Windows default" @{ audio_device = "" }))
  Row "Audio driver (restart)" @((Opt "Auto" @{ audio_driver = "" }), (Opt "wasapi" @{ audio_driver = "wasapi" }), (Opt "directsound" @{ audio_driver = "directsound" }))
  Row "Face button layout" @((Opt "Square = B (default)" @{ button_a = "south"; button_b = "west"; button_x = "east"; button_y = "north" }),
                            (Opt "Circle = B" @{ button_a = "south"; button_b = "east"; button_x = "west"; button_y = "north" }))
  Row "Graphics API (restart)" @((Opt "Auto" @{ backend = "auto" }), (Opt "Direct3D 12 (experimental)" @{ backend = "d3d12" }), (Opt "Direct3D 11 (experimental)" @{ backend = "d3d11" }), (Opt "Vulkan" @{ backend = "vulkan" }))
  Row "Anti-aliasing (restart)" @((Opt "4x MSAA" @{ msaa = "4" }), (Opt "Off" @{ msaa = "1" }))
  Row "Widescreen game fixes (restart)" (& $onoff "widescreen_fixes")
  Row "FPS counter" (& $onoff "show_fps")
  Row "Rumble" (& $onoff "rumble")
  # T99z49 gc2pc_dlss: DLSS 5 / neural rendering (F1 > DLSS Settings); off unless chosen here or in F1
  Row "DLSS 5 (restart; NVIDIA RTX)" @((Opt "Off" @{ dlss = "0" }), (Opt "On" @{ dlss = "1" }))
  Row "Lighting (neural rendering)" @((Opt "Off" @{ dlss_neural = "0" }), (Opt "Default" @{ dlss_neural = "1"; dlss_style = "default" }),
                                     (Opt "Cinematic" @{ dlss_neural = "1"; dlss_style = "cinematic" }), (Opt "Natural" @{ dlss_neural = "1"; dlss_style = "natural" }))
  Row "DLSS work resolution" @((Opt "100% (full)" @{ dlss_work_resolution = "100" }), (Opt "85%" @{ dlss_work_resolution = "85" }), (Opt "75%" @{ dlss_work_resolution = "75" }),
                              (Opt "67%" @{ dlss_work_resolution = "67" }), (Opt "50%" @{ dlss_work_resolution = "50" }))
  Row "Frame generation (gc2pc, 2x)" @((Opt "Off" @{ frame_gen = "0" }), (Opt "On" @{ frame_gen = "1" }))   # T99z57: gc2pc's own (was NVIDIA Smooth Motion)
  $p1 = @((Opt "Controller + keyboard (auto)" @{ input = "auto"; controller1 = "auto" }), (Opt "Keyboard only" @{ input = "keyboard" }))
  for ($n = 1; $n -le 4; $n++) { $p1 += (Opt "Controller $n + keyboard" @{ input = "auto"; controller1 = "$n" }) }
  Row "Controller (port 1)" $p1
  for ($port = 2; $port -le 4; $port++) {
    $po = @((Opt "Auto" @{ "controller$port" = "auto" }), (Opt "None" @{ "controller$port" = "none" }))
    for ($n = 1; $n -le 4; $n++) { $po += (Opt "Controller $n" @{ "controller$port" = "$n" }) }
    Row "Controller (port $port)" $po
  }
  if ($kbFrom) { Row "Keyboard controls" @((Opt "Same as $($kbFrom.Name)" $kbFrom.Keys)) }
  return $r
}
function Same-Value($a, $b) {
  $a = [string]$a; $b = [string]$b
  $x = 0.0; $y = 0.0
  if ([double]::TryParse($a, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$x) -and
      [double]::TryParse($b, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$y)) { return [math]::Abs($x - $y) -lt 1e-6 }
  return $a.Trim().ToLower() -eq $b.Trim().ToLower()
}
function Option-Matches($opt, $vals) {
  foreach ($k in $opt.Pairs.Keys) { if (-not $vals.Contains($k)) { return $false }; if (-not (Same-Value $vals[$k] $opt.Pairs[$k])) { return $false } }
  return $true
}

# ------------------------------------------------------------------ Universal settings dialog
# The F1 menu's settings, set once here for every game.  Ticked rows are kept in universal_settings.ini and written into each
# game's settings file; a game converted later gets them the first time it is started with Play.
function Show-UniversalSettings($sel) {
  $all = Get-PortList
  if (-not $all.Count) { [System.Windows.Forms.MessageBox]::Show("No converted games yet.", "gc2pc") | Out-Null; return }
  $tmplGame = if ($sel -and $sel.Dir) { $sel } else { $all[0] }
  $vals = (Read-IniPairs (Get-GameIni $tmplGame))[0]
  $prev = (Read-IniPairs $script:uniFile)[0]
  $kb = New-Object System.Collections.Specialized.OrderedDictionary
  foreach ($k in $vals.Keys) { if ($k.StartsWith("kb_")) { $kb[$k] = $vals[$k] } }
  $kbFrom = $null; if ($kb.Count) { $kbFrom = [pscustomobject]@{ Name = $tmplGame.Name; Keys = $kb } }
  $script:uRows = Get-F1Rows $kbFrom
  foreach ($k in $prev.Keys) { $vals[$k] = $prev[$k] }   # what was chosen last time shows first

  $script:uDlg = New-Object System.Windows.Forms.Form
  $script:uDlg.Text = "Universal settings (the F1 menu, for every game)"; $script:uDlg.Size = New-Object System.Drawing.Size(900, 700); $script:uDlg.StartPosition = "CenterParent"
  $script:uDlg.BackColor = $form.BackColor; $script:uDlg.ForeColor = $form.ForeColor; $script:uDlg.Font = $form.Font
  $lbl = New-Object System.Windows.Forms.Label; $lbl.AutoSize = $false; $lbl.Dock = "Top"; $lbl.Height = 54; $lbl.Padding = New-Object System.Windows.Forms.Padding(8, 6, 8, 0)
  $lbl.Text = "The in-game F1 menu's settings. Tick the ones every game should use and pick their values (current values from $($tmplGame.Name)). " +
              "Games you convert later get them the first time you press Play."
  $script:uGrid = New-Object System.Windows.Forms.DataGridView
  $script:uGrid.Dock = "Fill"; $script:uGrid.AllowUserToAddRows = $false; $script:uGrid.RowHeadersVisible = $false
  $script:uGrid.BackgroundColor = $list.BackColor; $script:uGrid.BorderStyle = "None"; $script:uGrid.EnableHeadersVisualStyles = $false
  $script:uGrid.ColumnHeadersDefaultCellStyle.BackColor = [System.Drawing.Color]::FromArgb(44, 44, 52); $script:uGrid.ColumnHeadersDefaultCellStyle.ForeColor = [System.Drawing.Color]::White
  $script:uGrid.DefaultCellStyle.BackColor = $list.BackColor; $script:uGrid.DefaultCellStyle.ForeColor = [System.Drawing.Color]::White
  $script:uGrid.DefaultCellStyle.SelectionBackColor = [System.Drawing.Color]::FromArgb(60, 90, 140)
  $c0 = New-Object System.Windows.Forms.DataGridViewCheckBoxColumn; $c0.Name = "Use"; $c0.HeaderText = "Use"; $c0.Width = 44; [void]$script:uGrid.Columns.Add($c0)
  $c1 = New-Object System.Windows.Forms.DataGridViewTextBoxColumn; $c1.Name = "Setting"; $c1.HeaderText = "Setting"; $c1.Width = 250; $c1.ReadOnly = $true; [void]$script:uGrid.Columns.Add($c1)
  $c2 = New-Object System.Windows.Forms.DataGridViewComboBoxColumn; $c2.Name = "Value"; $c2.HeaderText = "Value"; $c2.AutoSizeMode = "Fill"; $c2.FlatStyle = "Flat"; [void]$script:uGrid.Columns.Add($c2)
  $script:uGrid.Add_DataError({ param($s, $e) $e.ThrowException = $false })
  foreach ($row in $script:uRows) {
    $i = $script:uGrid.Rows.Add()
    $g = $script:uGrid.Rows[$i]
    $g.Cells["Setting"].Value = $row.Label
    $cell = $g.Cells["Value"]; foreach ($o in $row.Options) { [void]$cell.Items.Add($o.Text) }
    $pick = $row.Options[0]; foreach ($o in $row.Options) { if (Option-Matches $o $vals) { $pick = $o; break } }
    $cell.Value = $pick.Text
    $used = $true; foreach ($k in $row.Options[0].Pairs.Keys) { if (-not $prev.Contains($k)) { $used = $false } }
    $g.Cells["Use"].Value = $used
  }
  $row = New-Object System.Windows.Forms.FlowLayoutPanel; $row.Dock = "Bottom"; $row.Height = 48; $row.Padding = New-Object System.Windows.Forms.Padding(8, 6, 8, 6)
  $script:uDlg.Controls.Add($script:uGrid); $script:uDlg.Controls.Add($lbl); $script:uDlg.Controls.Add($row)
  $script:uAction = ""
  $bAll = New-Object System.Windows.Forms.Button; $bAll.Text = "Apply to all games"; $bAll.Width = 170
  $bSel = New-Object System.Windows.Forms.Button; $bSel.Text = "Apply to selected games"; $bSel.Width = 200
  $bTick = New-Object System.Windows.Forms.Button; $bTick.Text = "Tick all"; $bTick.Width = 90
  $bNone = New-Object System.Windows.Forms.Button; $bNone.Text = "Untick all"; $bNone.Width = 100
  $bCancel = New-Object System.Windows.Forms.Button; $bCancel.Text = "Cancel"; $bCancel.Width = 90
  # T99z90 gc2pc_dlsssetup: DLSS Setup (graphics card check, gc2pc's ReShade, DLSS files from their authors' pages) in its own window
  $bDlss = New-Object System.Windows.Forms.Button; $bDlss.Text = "DLSS Setup..."; $bDlss.Width = 130
  foreach ($b in @($bAll, $bSel, $bTick, $bNone, $bDlss, $bCancel)) { $b.Height = 32; $b.FlatStyle = "Flat"; $b.FlatAppearance.BorderSize = 0; $b.BackColor = [System.Drawing.Color]::FromArgb(52, 52, 60); $b.ForeColor = [System.Drawing.Color]::White; $row.Controls.Add($b) }
  $bAll.BackColor = [System.Drawing.Color]::FromArgb(88, 101, 242)
  $bAll.Add_Click({ $script:uAction = "all"; $script:uDlg.Close() })
  $bSel.Add_Click({ $script:uAction = "sel"; $script:uDlg.Close() })
  $bTick.Add_Click({ foreach ($r in $script:uGrid.Rows) { $r.Cells["Use"].Value = $true } })
  $bNone.Add_Click({ foreach ($r in $script:uGrid.Rows) { $r.Cells["Use"].Value = $false } })
  $bCancel.Add_Click({ $script:uAction = ""; $script:uDlg.Close() })
  $bDlss.Add_Click({
    if (-not (Test-Path $script:dlssSetupPs1)) { [System.Windows.Forms.MessageBox]::Show("DLSS_Setup.ps1 is missing next to the launcher.", "DLSS Setup") | Out-Null; return }
    Start-Process powershell.exe -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$($script:dlssSetupPs1)`"")
  })
  # a value picked from the list counts as "use this"
  $script:uGrid.Add_CurrentCellDirtyStateChanged({ if ($script:uGrid.IsCurrentCellDirty) { [void]$script:uGrid.CommitEdit("CurrentCellChange") } })
  $script:uGrid.Add_CellValueChanged({ param($s, $e) if ($e.RowIndex -ge 0 -and $e.ColumnIndex -eq 2) { $script:uGrid.Rows[$e.RowIndex].Cells["Use"].Value = $true } })
  [void]$script:uDlg.ShowDialog($form)
  [void]$script:uGrid.EndEdit()
  if (-not $script:uAction) { return }

  $chosen = New-Object System.Collections.Specialized.OrderedDictionary
  for ($i = 0; $i -lt $script:uGrid.Rows.Count; $i++) {
    $g = $script:uGrid.Rows[$i]; if ($g.Cells["Use"].Value -ne $true) { continue }
    $txt = [string]$g.Cells["Value"].Value
    foreach ($o in $script:uRows[$i].Options) { if ($o.Text -eq $txt) { foreach ($k in $o.Pairs.Keys) { $chosen[$k] = [string]$o.Pairs[$k] } } }
  }
  $out = @("; gc2pc universal settings (launcher: Universal settings): written into every converted game's .ini.")
  foreach ($k in $chosen.Keys) { $out += "$k=$($chosen[$k])" }
  [System.IO.File]::WriteAllLines($script:uniFile, [string[]]$out)
  if (-not $chosen.Count) { [System.Windows.Forms.MessageBox]::Show("Nothing ticked: no universal settings are kept now.", "gc2pc") | Out-Null; return }
  $targets = if ($script:uAction -eq "all") { $all } else { @(SelectedAll | Where-Object { $_.Built -and $_.Dir }) }
  if (-not $targets.Count) { [System.Windows.Forms.MessageBox]::Show("Select one or more converted games on the Games tab first.", "gc2pc") | Out-Null; return }
  $n = 0; $miss = @()
  foreach ($g in $targets) { if (Apply-Universal $g) { $n++ } else { $miss += $g.Name } }
  $msg = "F1 menu settings written to $n game(s)."
  if ($miss.Count) { $msg += "`n`nNo settings file yet (start the game once, then apply again): " + ($miss -join ", ") }
  [System.Windows.Forms.MessageBox]::Show($msg, "Universal settings") | Out-Null
}

# ------------------------------------------------------------------ memory cards
$script:SECTOR = 8192
function BE16($b, $o) { return ([int]$b[$o] -shl 8) -bor [int]$b[$o + 1] }
function BE32($b, $o) { return ([uint32]$b[$o] -shl 24) -bor ([uint32]$b[$o + 1] -shl 16) -bor ([uint32]$b[$o + 2] -shl 8) -bor [uint32]$b[$o + 3] }
# a save as the game sees it: the 0x40-byte directory entry and the data blocks (the bytes of a .gci file)
function New-Save($bytes, $from) {
  $id = [System.Text.Encoding]::ASCII.GetString($bytes, 0, 6)
  $name = [System.Text.Encoding]::GetEncoding(28591).GetString($bytes, 8, 32).Split([char]0)[0]
  $t = BE32 $bytes 0x28; $when = ""
  if ($t -ne [uint32]::MaxValue) { try { $when = (Get-Date "2000-01-01").AddSeconds([double]$t).ToString("yyyy-MM-dd HH:mm") } catch {} }
  return [pscustomobject]@{ Id = $id; Name = $name; Blocks = [int](($bytes.Length - 0x40) / $script:SECTOR); When = $when; From = $from; Bytes = $bytes }
}
# the file name the game's card code uses for a save in its saves folder (hle/card.c hostpath)
function Save-FileName($name) {
  $sb = New-Object System.Text.StringBuilder
  foreach ($ch in $name.ToCharArray()) { if ($sb.Length -ge 38) { break }; if ($ch -match '[0-9A-Za-z_.\-]') { [void]$sb.Append($ch) } else { [void]$sb.Append('_') } }
  return $sb.ToString() + ".gci"
}
function Read-GciFolder($dir, $from) {
  $r = @()
  if (-not $dir -or -not (Test-Path $dir -PathType Container)) { return $r }
  foreach ($f in Get-ChildItem $dir -Filter *.gci -File) {
    try { $b = [System.IO.File]::ReadAllBytes($f.FullName); if ($b.Length -ge 0x40) { $r += (New-Save $b $from) } } catch {}
  }
  return $r
}
# a Dolphin memory card image: 8 KB blocks; directory in block 1 or 2, block map in block 3 or 4 (the newer copy counts)
function Read-CardImage($path) {
  $S = $script:SECTOR; $r = @()
  $b = [System.IO.File]::ReadAllBytes($path)
  if ($b.Length -lt 5 * $S -or ($b.Length % $S) -ne 0) { throw "$path is not a GameCube memory card file" }
  $nblk = [int]($b.Length / $S)
  $d1 = BE16 $b ($S + 0x1ffa); $d2 = BE16 $b (2 * $S + 0x1ffa); $dd = ($d2 - $d1) -band 0xffff
  $dir = if ($dd -ne 0 -and $dd -lt 0x8000) { 2 * $S } else { $S }
  $b1 = BE16 $b (3 * $S + 4); $b2 = BE16 $b (4 * $S + 4); $bd = ($b2 - $b1) -band 0xffff
  $bat = if ($bd -ne 0 -and $bd -lt 0x8000) { 4 * $S } else { 3 * $S }
  for ($e = 0; $e -lt 127; $e++) {
    $o = $dir + 0x40 * $e
    if ((BE32 $b $o) -eq [uint32]::MaxValue) { continue }
    $first = BE16 $b ($o + 0x36); $cnt = BE16 $b ($o + 0x38)
    if ($first -lt 5 -or $first -ge $nblk -or $cnt -eq 0 -or $cnt -gt $nblk) { continue }
    $gci = New-Object byte[] (0x40 + $cnt * $S)
    [System.Array]::Copy($b, $o, $gci, 0, 0x40)
    $blk = $first; $k = 0
    while ($k -lt $cnt -and $blk -ge 5 -and $blk -lt $nblk) {
      [System.Array]::Copy($b, $blk * $S, $gci, 0x40 + $k * $S, $S); $k++
      $blk = BE16 $b ($bat + 0x0a + 2 * ($blk - 5))
    }
    if ($k -eq $cnt) { $r += (New-Save $gci "card") }
  }
  return $r
}
function Read-SlotB($src) {
  if (-not $src) { return @() }
  if (Test-Path $src -PathType Container) { return @(Read-GciFolder $src "card") }
  if (Test-Path $src -PathType Leaf) { return @(Read-CardImage $src) }
  throw "slot B card not found: $src"
}

function Show-MemoryCards($g) {
  if (-not $g -or -not $g.Built -or -not $g.Dir) { [System.Windows.Forms.MessageBox]::Show("Select a converted game first.", "gc2pc") | Out-Null; return }
  $script:mGame = $g; $script:mIni = Get-GameIni $g
  if (-not (Test-Path $script:mIni)) { [System.Windows.Forms.MessageBox]::Show("No settings file yet - start the game once.", "gc2pc") | Out-Null; return }
  $script:mDlg = New-Object System.Windows.Forms.Form
  $script:mDlg.Text = "Memory cards - $($g.Name)"; $script:mDlg.Size = New-Object System.Drawing.Size(980, 600); $script:mDlg.StartPosition = "CenterParent"
  $script:mDlg.BackColor = $form.BackColor; $script:mDlg.ForeColor = $form.ForeColor; $script:mDlg.Font = $form.Font
  $top = New-Object System.Windows.Forms.FlowLayoutPanel; $top.Dock = "Top"; $top.Height = 76; $top.Padding = New-Object System.Windows.Forms.Padding(8, 6, 8, 0)
  $l1 = New-Object System.Windows.Forms.Label; $l1.AutoSize = $true; $l1.Margin = New-Object System.Windows.Forms.Padding(0, 8, 6, 0); $l1.Text = "Slot B card:"
  $script:mPath = New-Object System.Windows.Forms.TextBox; $script:mPath.Width = 470; $script:mPath.ReadOnly = $true
  $script:mPath.BackColor = [System.Drawing.Color]::FromArgb(34, 34, 40); $script:mPath.ForeColor = [System.Drawing.Color]::White
  $script:mPath.Text = [string]((Read-IniPairs $script:mIni)[0]["card_b"])
  $bFile = New-Object System.Windows.Forms.Button; $bFile.Text = "Dolphin card file..."; $bFile.Width = 150
  $bDir = New-Object System.Windows.Forms.Button; $bDir.Text = ".gci folder..."; $bDir.Width = 110
  $bEject = New-Object System.Windows.Forms.Button; $bEject.Text = "No card"; $bEject.Width = 80
  $l2 = New-Object System.Windows.Forms.Label; $l2.AutoSize = $true; $l2.ForeColor = [System.Drawing.Color]::FromArgb(170, 170, 180)
  $l2.Text = "Left: slot B (only this game's saves are shown; the Dolphin card is never changed).  Right: slot A, the game's own saves folder."
  foreach ($c in @($l1, $script:mPath, $bFile, $bDir, $bEject, $l2)) { $top.Controls.Add($c) }
  $top.SetFlowBreak($bEject, $true)
  function Mk-List() {
    $lv = New-Object System.Windows.Forms.ListView; $lv.View = "Details"; $lv.FullRowSelect = $true; $lv.MultiSelect = $true; $lv.HideSelection = $false
    $lv.BackColor = [System.Drawing.Color]::FromArgb(34, 34, 40); $lv.ForeColor = [System.Drawing.Color]::White; $lv.Dock = "Fill"
    [void]$lv.Columns.Add("Save", 230); [void]$lv.Columns.Add("Blocks", 60); [void]$lv.Columns.Add("Saved", 130)
    return $lv
  }
  $script:mB = Mk-List; $script:mA = Mk-List
  $split = New-Object System.Windows.Forms.TableLayoutPanel; $split.Dock = "Fill"; $split.ColumnCount = 2; $split.RowCount = 1
  [void]$split.ColumnStyles.Add((New-Object System.Windows.Forms.ColumnStyle("Percent", 50))); [void]$split.ColumnStyles.Add((New-Object System.Windows.Forms.ColumnStyle("Percent", 50)))
  $split.Controls.Add($script:mB, 0, 0); $split.Controls.Add($script:mA, 1, 0)
  $row = New-Object System.Windows.Forms.FlowLayoutPanel; $row.Dock = "Bottom"; $row.Height = 48; $row.Padding = New-Object System.Windows.Forms.Padding(8, 6, 8, 6)
  $bCopy = New-Object System.Windows.Forms.Button; $bCopy.Text = "Copy to slot A  >>"; $bCopy.Width = 170
  $bImport = New-Object System.Windows.Forms.Button; $bImport.Text = "Import .gci file to slot A..."; $bImport.Width = 220
  $bOpen = New-Object System.Windows.Forms.Button; $bOpen.Text = "Open saves folder"; $bOpen.Width = 160
  $bClose = New-Object System.Windows.Forms.Button; $bClose.Text = "Close"; $bClose.Width = 90
  foreach ($b in @($bFile, $bDir, $bEject, $bCopy, $bImport, $bOpen, $bClose)) { $b.Height = 30; $b.FlatStyle = "Flat"; $b.FlatAppearance.BorderSize = 0; $b.BackColor = [System.Drawing.Color]::FromArgb(52, 52, 60); $b.ForeColor = [System.Drawing.Color]::White }
  $bCopy.BackColor = [System.Drawing.Color]::FromArgb(88, 101, 242)
  foreach ($b in @($bCopy, $bImport, $bOpen, $bClose)) { $row.Controls.Add($b) }
  $script:mDlg.Controls.Add($split); $script:mDlg.Controls.Add($top); $script:mDlg.Controls.Add($row)

  $bFile.Add_Click({
    $d = New-Object System.Windows.Forms.OpenFileDialog; $d.Title = "Pick a Dolphin memory card file"
    $d.Filter = "GameCube memory card (*.raw;*.gcp)|*.raw;*.gcp|All files (*.*)|*.*"
    $dol = Join-Path ([Environment]::GetFolderPath("MyDocuments")) "Dolphin Emulator\GC"; if (Test-Path $dol) { $d.InitialDirectory = $dol }
    if ($d.ShowDialog() -eq "OK") { Set-SlotB $d.FileName }
  })
  $bDir.Add_Click({
    $d = New-Object System.Windows.Forms.FolderBrowserDialog; $d.Description = "Pick a folder of .gci saves (Dolphin's GCI folder, e.g. Dolphin Emulator\GC\USA\Card A)"
    if ($d.ShowDialog() -eq "OK") { Set-SlotB $d.SelectedPath }
  })
  $bEject.Add_Click({ Set-SlotB "" })
  $bCopy.Add_Click({ Copy-ToSlotA })
  $bImport.Add_Click({
    $d = New-Object System.Windows.Forms.OpenFileDialog; $d.Title = "Pick .gci save files"; $d.Filter = "GameCube save (*.gci)|*.gci|All files (*.*)|*.*"; $d.Multiselect = $true
    if ($d.ShowDialog() -ne "OK") { return }
    $saves = @(); foreach ($f in $d.FileNames) { try { $b = [System.IO.File]::ReadAllBytes($f); if ($b.Length -ge 0x40) { $saves += (New-Save $b "file") } } catch {} }
    Write-SlotA $saves
  })
  $bOpen.Add_Click({ $s = Join-Path $script:mGame.Dir "saves"; New-Item -ItemType Directory -Force $s | Out-Null; Start-Process explorer.exe $s })
  $bClose.Add_Click({ $script:mDlg.Close() })
  Refresh-Cards
  [void]$script:mDlg.ShowDialog($form)
}
function Set-SlotB($p) {
  $pairs = New-Object System.Collections.Specialized.OrderedDictionary; $pairs["card_b"] = $p
  [void](Set-IniValues $script:mIni $pairs); $script:mPath.Text = $p; Refresh-Cards
}
function Fill-CardList($lv, $saves) {
  $lv.BeginUpdate(); $lv.Items.Clear()
  foreach ($s in $saves) { $it = New-Object System.Windows.Forms.ListViewItem($s.Name); [void]$it.SubItems.Add([string]$s.Blocks); [void]$it.SubItems.Add($s.When); $it.Tag = $s; [void]$lv.Items.Add($it) }
  $lv.EndUpdate()
}
function Refresh-Cards {
  $id = [string]$script:mGame.Id
  $a = @(Read-GciFolder (Join-Path $script:mGame.Dir "saves") "A" | Where-Object { $_.Id -eq $id })
  Fill-CardList $script:mA $a
  $b = @()
  try { $b = @(Read-SlotB $script:mPath.Text | Where-Object { $_.Id -eq $id }) } catch { [System.Windows.Forms.MessageBox]::Show($_.Exception.Message, "Memory cards") | Out-Null }
  # what the game itself saved to slot B (kept beside the card, in saves_slotB) replaces the card's copy of that save
  foreach ($w in @(Read-GciFolder (Join-Path $script:mGame.Dir "saves_slotB") "B" | Where-Object { $_.Id -eq $id })) { $b = @($b | Where-Object { $_.Name -ne $w.Name }) + $w }
  Fill-CardList $script:mB $b
  $script:mA.Columns[0].Text = "Slot A: $($a.Count) save(s)"
  $script:mB.Columns[0].Text = $(if ($script:mPath.Text) { "Slot B: $($b.Count) save(s) for $id" } else { "Slot B: no card" })
}
function Write-SlotA($saves) {
  if (-not $saves.Count) { return }
  $dir = Join-Path $script:mGame.Dir "saves"; New-Item -ItemType Directory -Force $dir | Out-Null
  $n = 0; $stamp = (Get-Date).ToString("yyyyMMdd-HHmmss")
  foreach ($s in $saves) {
    if ($s.Id -ne [string]$script:mGame.Id) {
      $r = [System.Windows.Forms.MessageBox]::Show("'$($s.Name)' belongs to game $($s.Id), not $($script:mGame.Id). The game will not see it. Copy anyway?", "Memory cards", "YesNo", "Warning")
      if ($r -ne "Yes") { continue }
    }
    $dst = Join-Path $dir (Save-FileName $s.Name)
    if (Test-Path $dst) {
      $r = [System.Windows.Forms.MessageBox]::Show("Slot A already has '$($s.Name)'. Replace it?`n`n(The old one is kept as $(Split-Path $dst -Leaf).before-$stamp)", "Memory cards", "YesNo", "Question")
      if ($r -ne "Yes") { continue }
      Copy-Item $dst "$dst.before-$stamp" -Force
    }
    [System.IO.File]::WriteAllBytes($dst, [byte[]]$s.Bytes); $n++
  }
  Refresh-Cards
  if ($n) { [System.Windows.Forms.MessageBox]::Show("$n save(s) copied to slot A.", "Memory cards") | Out-Null }
}
function Copy-ToSlotA {
  $sel = @(); foreach ($it in $script:mB.SelectedItems) { $sel += $it.Tag }
  if (-not $sel.Count) { [System.Windows.Forms.MessageBox]::Show("Select the slot B save(s) to copy first.", "Memory cards") | Out-Null; return }
  Write-SlotA $sel
}
