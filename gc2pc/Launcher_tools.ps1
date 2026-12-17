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

# ------------------------------------------------------------------ T99z97 gc2pc_pads: Controllers
# Who is player 1-4, the default light colour of PlayStation controllers and each game's colour.  Kept in controllers.ini in the
# gc2pc folder (the games and the GameCube Menu read it) and, for a game's colour, in that game's .ini (controller_light).
# Stick calibration needs the controller itself: "Calibrate sticks..." opens the GameCube Menu on its Controllers page.
$script:padsFile = Join-Path $root "controllers.ini"
$script:LIGHTS = @(@("Off (controller's own)", "off"), @("Red", "FF0000"), @("Orange", "FF5000"), @("Gold", "FFA000"), @("Yellow", "FFC800"),
                   @("Lime", "80FF00"), @("Green", "00E000"), @("Teal", "00FF90"), @("Cyan", "00D0FF"), @("Sky blue", "0090FF"), @("Blue", "0030FF"),
                   @("GameCube indigo", "8000FF"), @("Purple", "B000FF"), @("Violet", "E000FF"), @("Magenta", "FF00C0"), @("Pink", "FF2080"), @("White", "FFFFFF"))   # T99z99: more colours
# T99z102 gc2pc_padscan (GC2PC_NO_PADSCAN=1: off): the window finds the controllers connected now itself, through the SDL3.dll
# gc2pc ships (the same library the games use), and names each one the way a game does in controllers.ini, so a player chosen
# here is the same controller in every game.  Before, it listed only controllers a game or the GameCube Menu had already seen.
$script:padScanCs = @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
public static class Gc2pcSdl {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr LoadLibraryW(string path);
    [DllImport("SDL3.dll")] [return: MarshalAs(UnmanagedType.I1)] static extern bool SDL_InitSubSystem(uint flags);
    [DllImport("SDL3.dll")] static extern void SDL_QuitSubSystem(uint flags);
    [DllImport("SDL3.dll")] static extern void SDL_UpdateJoysticks();
    [DllImport("SDL3.dll")] static extern IntPtr SDL_GetJoysticks(out int count);
    [DllImport("SDL3.dll")] static extern void SDL_free(IntPtr p);
    [DllImport("SDL3.dll")] [return: MarshalAs(UnmanagedType.I1)] static extern bool SDL_IsGamepad(uint id);
    [DllImport("SDL3.dll")] static extern IntPtr SDL_OpenGamepad(uint id);
    [DllImport("SDL3.dll")] static extern void SDL_CloseGamepad(IntPtr gp);
    [DllImport("SDL3.dll")] static extern ushort SDL_GetGamepadVendor(IntPtr gp);
    [DllImport("SDL3.dll")] static extern ushort SDL_GetGamepadProduct(IntPtr gp);
    [DllImport("SDL3.dll")] static extern IntPtr SDL_GetGamepadSerial(IntPtr gp);
    [DllImport("SDL3.dll")] static extern IntPtr SDL_GetGamepadName(IntPtr gp);
    [DllImport("SDL3.dll")] static extern IntPtr SDL_GetGamepadJoystick(IntPtr gp);
    [DllImport("SDL3.dll")] static extern Guid16 SDL_GetJoystickGUID(IntPtr joy);
    [DllImport("SDL3.dll")] static extern IntPtr SDL_GetError();
    [StructLayout(LayoutKind.Sequential)] struct Guid16 { public ulong lo, hi; }
    const uint SDL_INIT_GAMEPAD = 0x2000;   /* (the joystick system comes with it) */
    public static string Error = "";

    static byte[] Utf8(IntPtr p) {
        if (p == IntPtr.Zero) return new byte[0];
        int n = 0; while (Marshal.ReadByte(p, n) != 0) n++;
        byte[] b = new byte[n]; Marshal.Copy(p, b, 0, n); return b;
    }
    /* the same name a game gives a controller in controllers.ini (platform_aurora.cpp pads::key_of): vendor-product plus an FNV-1a hash
       of the serial number, else vendor-product plus SDL's GUID */
    public static string KeyOf(ushort v, ushort pr, byte[] serial, byte[] guid) {
        if (serial != null && serial.Length > 0) {
            uint h = 2166136261u; foreach (byte c in serial) { h ^= c; h *= 16777619u; }
            return string.Format("{0:x4}-{1:x4}-{2:x8}", v, pr, h);
        }
        StringBuilder g = new StringBuilder(); foreach (byte c in guid) g.Append(c.ToString("x2"));
        return string.Format("{0:x4}-{1:x4}-g{2}", v, pr, g);
    }
    /* the controllers connected now, as "key<TAB>name" lines; empty when SDL3.dll cannot be used (Error says why) */
    public static string[] Scan(string dllPath, int settleMs) {
        List<string> outp = new List<string>();
        Error = "";
        try {
            if (Environment.OSVersion.Platform == PlatformID.Win32NT && LoadLibraryW(dllPath) == IntPtr.Zero) { Error = "cannot load " + dllPath; return outp.ToArray(); }
            if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) { Error = "SDL: " + Encoding.UTF8.GetString(Utf8(SDL_GetError())); return outp.ToArray(); }
            try {
                for (int t = 0; t < settleMs; t += 50) { SDL_UpdateJoysticks(); System.Threading.Thread.Sleep(50); }   /* wireless / HID controllers report in */
                SDL_UpdateJoysticks();
                int n; IntPtr ids = SDL_GetJoysticks(out n);
                if (ids == IntPtr.Zero) return outp.ToArray();
                try {
                    for (int i = 0; i < n; i++) {
                        uint id = (uint)Marshal.ReadInt32(ids, i * 4);
                        if (!SDL_IsGamepad(id)) continue;
                        IntPtr gp = SDL_OpenGamepad(id); if (gp == IntPtr.Zero) continue;
                        try {
                            Guid16 g = SDL_GetJoystickGUID(SDL_GetGamepadJoystick(gp));
                            byte[] gb = new byte[16]; Array.Copy(BitConverter.GetBytes(g.lo), 0, gb, 0, 8); Array.Copy(BitConverter.GetBytes(g.hi), 0, gb, 8, 8);
                            string key = KeyOf(SDL_GetGamepadVendor(gp), SDL_GetGamepadProduct(gp), Utf8(SDL_GetGamepadSerial(gp)), gb);
                            string name = Encoding.UTF8.GetString(Utf8(SDL_GetGamepadName(gp))).Replace("\t", " ").Replace("\r", " ").Replace("\n", " ");
                            if (name.Length == 0) name = "Controller";
                            outp.Add(key + "\t" + name);
                        } finally { SDL_CloseGamepad(gp); }
                    }
                } finally { SDL_free(ids); }
            } finally { SDL_QuitSubSystem(SDL_INIT_GAMEPAD); }
        } catch (Exception e) { Error = e.Message; }
        return outp.ToArray();
    }
}
'@
function Get-PadsDll {   # SDL3.dll: the one in the gc2pc folder, else a converted game's
  $p = Join-Path $root "SDL3.dll"; if (Test-Path -LiteralPath $p) { return $p }
  $ports = Join-Path $root "Ports"
  if (Test-Path -LiteralPath $ports) {
    $f = @(Get-ChildItem -LiteralPath $ports -Filter "SDL3.dll" -Recurse -Depth 1 -File -ErrorAction SilentlyContinue | Select-Object -First 1)
    if ($f.Count) { return $f[0].FullName }
  }
  return $null
}
function Get-LivePads {   # the controllers connected now: @(Key, Name) objects; $script:padScanNote says why the list may be empty
  $script:padScanNote = ""
  if ($env:GC2PC_NO_PADSCAN -eq "1") { $script:padScanNote = "off"; return @() }
  if (-not [Environment]::Is64BitProcess) { $script:padScanNote = "this window runs as a 32-bit program"; return @() }
  $dll = Get-PadsDll
  if (-not $dll) { $script:padScanNote = "SDL3.dll not found (it comes with the first converted game or the GameCube Menu)"; return @() }
  try {
    if (-not ("Gc2pcSdl" -as [type])) { Add-Type -TypeDefinition $script:padScanCs -Language CSharp -ErrorAction Stop }
    $lines = [Gc2pcSdl]::Scan($dll, 500)
    if ([Gc2pcSdl]::Error) { $script:padScanNote = [Gc2pcSdl]::Error }
  } catch { $script:padScanNote = $_.Exception.Message; return @() }
  $out = @()
  foreach ($l in $lines) { $t = ([string]$l).Split("`t"); if ($t.Count -ge 2 -and $t[0]) { $out += [pscustomobject]@{ Key = $t[0]; Name = $t[1] } } }
  return $out
}
# a section for each connected controller controllers.ini does not have yet (the games and the GameCube Menu then know its name)
function Add-PadSections($live, $known) {
  $add = @($live | Where-Object { $k = $_.Key; -not ($known | Where-Object { $_.Key -eq $k -and $_.InFile }) })
  if (-not $add.Count -or -not (Test-Path $script:padsFile)) { return }
  $lines = New-Object System.Collections.ArrayList
  foreach ($l in [System.IO.File]::ReadAllLines($script:padsFile)) { [void]$lines.Add($l) }
  foreach ($c in $add) { [void]$lines.Add(""); [void]$lines.Add("[$($c.Key)]"); [void]$lines.Add("name=$($c.Name)"); [void]$lines.Add("last_used=0") }
  [System.IO.File]::WriteAllLines($script:padsFile, [string[]]$lines.ToArray())
}
function Read-PadsFile {
  $top = @{ light_default = "off"; player1 = "auto"; player2 = "auto"; player3 = "auto"; player4 = "auto" }
  $known = New-Object System.Collections.ArrayList
  if (Test-Path $script:padsFile) {
    $cur = $null
    foreach ($line in [System.IO.File]::ReadAllLines($script:padsFile)) {
      $t = $line.Trim(); if (-not $t -or $t.StartsWith(";") -or $t.StartsWith("#")) { continue }
      if ($t.StartsWith("[")) { $cur = [pscustomobject]@{ Key = $t.Trim("[", "]"); Name = ""; InFile = $true; Live = $false }; [void]$known.Add($cur); continue }
      $eq = $t.IndexOf("="); if ($eq -lt 1) { continue }
      $k = $t.Substring(0, $eq).Trim().ToLower(); $v = $t.Substring($eq + 1).Trim()
      if ($cur) { if ($k -eq "name") { $cur.Name = $v } } elseif ($top.ContainsKey($k)) { $top[$k] = $v }
    }
  }
  return @($top, $known)
}
# the top keys of controllers.ini; the controllers' own sections (calibration, last used) are kept as they are
function Write-PadsTop($top) {
  $lines = New-Object System.Collections.ArrayList
  if (Test-Path $script:padsFile) { foreach ($l in [System.IO.File]::ReadAllLines($script:padsFile)) { [void]$lines.Add($l) } }
  else { [void]$lines.Add("; gc2pc controllers (GameCube Menu: Launcher Settings > Controllers; gc2pc launcher: Controllers).") }
  foreach ($k in @("light_default", "player1", "player2", "player3", "player4")) {
    $done = $false; $firstSection = $lines.Count
    for ($i = 0; $i -lt $lines.Count; $i++) {
      $t = ([string]$lines[$i]).Trim()
      if ($t.StartsWith("[")) { $firstSection = $i; break }
      $eq = $t.IndexOf("="); if ($eq -lt 1 -or $t.StartsWith(";")) { continue }
      if ($t.Substring(0, $eq).Trim().ToLower() -eq $k) { $lines[$i] = "$k=$($top[$k])"; $done = $true; break }
    }
    if (-not $done) { $lines.Insert($firstSection, "$k=$($top[$k])") }
  }
  [System.IO.File]::WriteAllLines($script:padsFile, [string[]]$lines.ToArray())
}
function Light-Text($v) { foreach ($l in $script:LIGHTS) { if ($l[1] -eq ([string]$v).ToUpper() -or $l[1] -eq ([string]$v).ToLower()) { return $l[0] } }; return $null }
function Light-Value($text) { foreach ($l in $script:LIGHTS) { if ($l[0] -eq $text) { return $l[1] } }; return $null }

function Show-Controllers {
  $r = Read-PadsFile; $top = $r[0]; $known = $r[1]
  $live = @(Get-LivePads)   # T99z102
  foreach ($c in $live) {
    $k = $c.Key; $m = @($known | Where-Object { $_.Key -eq $k })
    if ($m.Count) { $m[0].Live = $true; if (-not $m[0].Name) { $m[0].Name = $c.Name } }
    else { [void]$known.Add([pscustomobject]@{ Key = $c.Key; Name = $c.Name; InFile = $false; Live = $true }) }
  }
  $script:padDlg = New-Object System.Windows.Forms.Form
  $script:padDlg.Text = "Controllers"; $script:padDlg.Size = New-Object System.Drawing.Size(760, 640); $script:padDlg.StartPosition = "CenterParent"
  $script:padDlg.BackColor = $form.BackColor; $script:padDlg.ForeColor = $form.ForeColor; $script:padDlg.Font = $form.Font
  $lbl = New-Object System.Windows.Forms.Label; $lbl.AutoSize = $false; $lbl.Dock = "Top"; $lbl.Height = 54; $lbl.Padding = New-Object System.Windows.Forms.Padding(8, 6, 8, 0)
  $lbl.Text = "Auto: one controller is player 1; with several, player 1 is the one you played with last (then the order they were connected). " +
              "Connected controllers are found when this window opens (plug one in, then press Refresh); ones used before are listed too. The light colour is for PlayStation 4 / 5 controllers."
  if ($script:padScanNote -and $script:padScanNote -ne "off") { $lbl.Text += "`r`nConnected controllers could not be read: $($script:padScanNote). Controllers a game or the GameCube Menu has seen are listed." }
  elseif ($known.Count -eq 0) { $lbl.Text += "`r`nNo controllers found. Plug one in and press Refresh." }   # T99z98c, T99z102
  $lbl.Height = 72
  $top2 = New-Object System.Windows.Forms.TableLayoutPanel; $top2.Dock = "Top"; $top2.Height = 170; $top2.ColumnCount = 2; $top2.Padding = New-Object System.Windows.Forms.Padding(8, 0, 8, 0)
  [void]$top2.ColumnStyles.Add((New-Object System.Windows.Forms.ColumnStyle("Absolute", 220))); [void]$top2.ColumnStyles.Add((New-Object System.Windows.Forms.ColumnStyle("Percent", 100)))
  $script:padCombo = @{}
  $choices = @(@("Auto (the controller used last)", "auto"), @("None", "none"))
  foreach ($c in $known) { $nm = if ($c.Name) { $c.Name } else { "Controller" }; if ($c.Live) { $nm += " (connected)" }
    $choices += ,@("$nm  [$($c.Key.Substring(0, [Math]::Min(9, $c.Key.Length)))...]", $c.Key) }
  function Add-Row($text, $items, $sel) {
    $l = New-Object System.Windows.Forms.Label; $l.Text = $text; $l.AutoSize = $true; $l.Anchor = "Left"; $l.Margin = New-Object System.Windows.Forms.Padding(0, 8, 0, 0)
    $cb = New-Object System.Windows.Forms.ComboBox; $cb.DropDownStyle = "DropDownList"; $cb.Dock = "Fill"; $cb.FlatStyle = "Flat"
    $cb.BackColor = [System.Drawing.Color]::FromArgb(44, 44, 52); $cb.ForeColor = [System.Drawing.Color]::White
    foreach ($i in $items) { [void]$cb.Items.Add($i) }
    if ($sel -ge 0 -and $sel -lt $cb.Items.Count) { $cb.SelectedIndex = $sel } else { $cb.SelectedIndex = 0 }
    $top2.Controls.Add($l); $top2.Controls.Add($cb); return $cb
  }
  for ($p = 1; $p -le 4; $p++) {
    $want = [string]$top["player$p"]; $sel = 0
    for ($i = 0; $i -lt $choices.Count; $i++) { if ($choices[$i][1] -eq $want) { $sel = $i } }
    $script:padCombo[$p] = Add-Row "Player $p" ($choices | ForEach-Object { $_[0] }) $sel
  }
  $lightNames = @($script:LIGHTS | ForEach-Object { $_[0] })
  $dsel = [Array]::IndexOf($lightNames, (Light-Text $top["light_default"])); if ($dsel -lt 0) { $dsel = 0 }
  $script:padLight = Add-Row "Default light colour" $lightNames $dsel

  $script:padGrid = New-Object System.Windows.Forms.DataGridView
  $script:padGrid.Dock = "Fill"; $script:padGrid.AllowUserToAddRows = $false; $script:padGrid.RowHeadersVisible = $false
  $script:padGrid.BackgroundColor = $list.BackColor; $script:padGrid.BorderStyle = "None"; $script:padGrid.EnableHeadersVisualStyles = $false
  $script:padGrid.ColumnHeadersDefaultCellStyle.BackColor = [System.Drawing.Color]::FromArgb(44, 44, 52); $script:padGrid.ColumnHeadersDefaultCellStyle.ForeColor = [System.Drawing.Color]::White
  $script:padGrid.DefaultCellStyle.BackColor = $list.BackColor; $script:padGrid.DefaultCellStyle.ForeColor = [System.Drawing.Color]::White
  $script:padGrid.DefaultCellStyle.SelectionBackColor = [System.Drawing.Color]::FromArgb(60, 90, 140)
  $g1 = New-Object System.Windows.Forms.DataGridViewTextBoxColumn; $g1.Name = "Game"; $g1.HeaderText = "Game"; $g1.Width = 380; $g1.ReadOnly = $true; [void]$script:padGrid.Columns.Add($g1)
  $g2 = New-Object System.Windows.Forms.DataGridViewComboBoxColumn; $g2.Name = "Light"; $g2.HeaderText = "Light colour in this game"; $g2.AutoSizeMode = "Fill"; $g2.FlatStyle = "Flat"
  [void]$g2.Items.Add("Default"); foreach ($n in $lightNames) { [void]$g2.Items.Add($n) }; [void]$script:padGrid.Columns.Add($g2)
  $script:padGrid.Add_DataError({ param($s, $e) $e.ThrowException = $false })
  $script:padGames = @()
  foreach ($g in (Get-PortList)) {
    $ini = Get-GameIni $g; if (-not $ini -or -not (Test-Path $ini)) { continue }
    $v = (Read-IniPairs $ini)[0]["controller_light"]; $txt = "Default"; if ($v -and $v -ne "default") { $t = Light-Text $v; if ($t) { $txt = $t } }
    $i = $script:padGrid.Rows.Add(); $script:padGrid.Rows[$i].Cells["Game"].Value = $g.Name; $script:padGrid.Rows[$i].Cells["Light"].Value = $txt
    $script:padGames += [pscustomobject]@{ Ini = $ini; Was = $txt }
  }
  $script:padGrid.Add_CurrentCellDirtyStateChanged({ if ($script:padGrid.IsCurrentCellDirty) { [void]$script:padGrid.CommitEdit("CurrentCellChange") } })

  $row = New-Object System.Windows.Forms.FlowLayoutPanel; $row.Dock = "Bottom"; $row.Height = 48; $row.Padding = New-Object System.Windows.Forms.Padding(8, 6, 8, 6)
  $script:padDlg.Controls.Add($script:padGrid); $script:padDlg.Controls.Add($top2); $script:padDlg.Controls.Add($lbl); $script:padDlg.Controls.Add($row)
  $script:padAction = ""
  $bSave = New-Object System.Windows.Forms.Button; $bSave.Text = "Save"; $bSave.Width = 110
  $bCal = New-Object System.Windows.Forms.Button; $bCal.Text = "Calibrate sticks..."; $bCal.Width = 170
  $bCancel = New-Object System.Windows.Forms.Button; $bCancel.Text = "Cancel"; $bCancel.Width = 90
  $bRefresh = New-Object System.Windows.Forms.Button; $bRefresh.Text = "Refresh"; $bRefresh.Width = 100   # T99z102: look for controllers again
  foreach ($b in @($bSave, $bCal, $bRefresh, $bCancel)) { $b.Height = 32; $b.FlatStyle = "Flat"; $b.FlatAppearance.BorderSize = 0; $b.BackColor = [System.Drawing.Color]::FromArgb(52, 52, 60); $b.ForeColor = [System.Drawing.Color]::White; $row.Controls.Add($b) }
  $bSave.BackColor = [System.Drawing.Color]::FromArgb(88, 101, 242)
  $bSave.Add_Click({ $script:padAction = "save"; $script:padDlg.Close() })
  $bCancel.Add_Click({ $script:padAction = ""; $script:padDlg.Close() })
  $bRefresh.Add_Click({ $script:padAction = "refresh"; $script:padDlg.Close() })
  $bCal.Add_Click({
    $menuExe = Join-Path $root "GameCubeMenu.exe"
    if (-not (Test-Path $menuExe)) { [System.Windows.Forms.MessageBox]::Show("Stick calibration is in the GameCube Menu (Launcher Settings > Controllers). Make the GameCube Menu first with 'Make GameCube Menu.bat'.", "Controllers") | Out-Null; return }
    $env:GC2PC_OPEN_PAGE = "controllers"   # this launch only: the menu opens on its Controllers page
    try { Start-Process -FilePath $menuExe -WorkingDirectory $root } finally { Remove-Item Env:GC2PC_OPEN_PAGE -ErrorAction SilentlyContinue }
  })
  [void]$script:padDlg.ShowDialog($form)
  [void]$script:padGrid.EndEdit()
  if ($script:padAction -eq "refresh") { Show-Controllers; return }   # (choices not saved yet are read again from the file)
  if ($script:padAction -ne "save") { return }
  for ($p = 1; $p -le 4; $p++) { $top["player$p"] = $choices[$script:padCombo[$p].SelectedIndex][1] }
  $top["light_default"] = Light-Value ([string]$script:padLight.SelectedItem)
  try { Write-PadsTop $top; Add-PadSections $live $known } catch { [System.Windows.Forms.MessageBox]::Show("Could not write controllers.ini: $($_.Exception.Message)", "Controllers") | Out-Null; return }
  $n = 0
  for ($i = 0; $i -lt $script:padGames.Count; $i++) {
    $txt = [string]$script:padGrid.Rows[$i].Cells["Light"].Value; if ($txt -eq $script:padGames[$i].Was) { continue }
    $val = if ($txt -eq "Default") { "default" } else { Light-Value $txt }
    if ($val -and (Set-IniValues $script:padGames[$i].Ini @{ controller_light = $val })) { $n++ }
  }
  $status.Text = "Controllers saved" + $(if ($n) { "; light colour changed in $n game(s)." } else { "." })
}

# ------------------------------------------------------------------ RetroAchievements (T99z98 gc2pc_retroach)
# Sign in once; retroachievements.ini keeps the user name and the token RetroAchievements gives back (never the password).
# The converted games read it and use RetroAchievements in Casual mode (recompiled ports may not use Hardcore).
$script:raFile = Join-Path $root "retroachievements.ini"
$script:raAgent = "gc2pc/3.1.1 (GameCube static recompiler; Windows)"
function Read-RaFile {
  $v = @{ user = ""; token = ""; popups = "1"; enabled = "1" }
  if (Test-Path $script:raFile) {
    foreach ($line in [System.IO.File]::ReadAllLines($script:raFile)) {
      $t = $line.Trim(); if (-not $t -or $t.StartsWith(";")) { continue }
      $eq = $t.IndexOf("="); if ($eq -lt 1) { continue }
      $k = $t.Substring(0, $eq).Trim().ToLower(); if ($v.ContainsKey($k)) { $v[$k] = $t.Substring($eq + 1).Trim() }
    }
  }
  return $v
}
function Write-RaFile($v) {
  $lines = @("; gc2pc RetroAchievements sign-in (gc2pc launcher: RetroAchievements; GameCube Menu: Launcher Settings > RetroAchievements).",
             "; The token below signs you in - do not share this file.  Sign out (or delete this file) to remove it.",
             "user=$($v.user)", "token=$($v.token)", "popups=$($v.popups)", "enabled=$($v.enabled)")
  [System.IO.File]::WriteAllLines($script:raFile, [string[]]$lines)
}
function Invoke-RaLogin($user, $pass) {
  [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
  $body = "r=login2&u=" + [Uri]::EscapeDataString($user) + "&p=" + [Uri]::EscapeDataString($pass)
  $wc = New-Object System.Net.WebClient
  $wc.Headers["User-Agent"] = $script:raAgent; $wc.Headers["Content-Type"] = "application/x-www-form-urlencoded"
  $text = $null
  try { $text = $wc.UploadString("https://retroachievements.org/dorequest.php", "POST", $body) }
  catch {
    $ex = $_.Exception; while ($ex -and -not ($ex -is [System.Net.WebException])) { $ex = $ex.InnerException }   # PowerShell wraps it
    $resp = if ($ex) { $ex.Response } else { $null }
    if (-not $resp) { $why = if ($ex) { $ex.Message } else { $_.Exception.Message }; $wc.Dispose(); return @{ ok = $false; msg = "RetroAchievements could not be reached: $why" } }
    $sr = New-Object System.IO.StreamReader($resp.GetResponseStream()); $text = $sr.ReadToEnd(); $sr.Close()   # a refused sign-in comes as HTTP 401 with the reason
  }
  $wc.Dispose()
  try { $j = $text | ConvertFrom-Json } catch { return @{ ok = $false; msg = "RetroAchievements gave an answer gc2pc does not understand." } }
  if ($j.Success -and $j.Token) { return @{ ok = $true; user = [string]$j.User; token = [string]$j.Token } }
  $m = if ($j.Error) { [string]$j.Error } else { "The sign-in was refused." }
  return @{ ok = $false; msg = $m }
}
function Show-RetroAchievements {
  $v = Read-RaFile
  $script:raDlg = New-Object System.Windows.Forms.Form
  $script:raDlg.Text = "RetroAchievements"; $script:raDlg.Size = New-Object System.Drawing.Size(560, 430); $script:raDlg.StartPosition = "CenterParent"
  $script:raDlg.FormBorderStyle = "FixedDialog"; $script:raDlg.MaximizeBox = $false; $script:raDlg.MinimizeBox = $false
  $script:raDlg.BackColor = $form.BackColor; $script:raDlg.ForeColor = $form.ForeColor; $script:raDlg.Font = $form.Font
  $info = New-Object System.Windows.Forms.Label; $info.Location = New-Object System.Drawing.Point(16, 12); $info.Size = New-Object System.Drawing.Size(512, 92)
  $info.Text = "Earn RetroAchievements in the converted games. Sign in once with your retroachievements.org account; " +
               "gc2pc keeps only your user name and a sign-in token (not your password).`n`n" +
               "Casual mode only: recompiled PC ports may use the achievement sets in Casual (softcore) mode, not Hardcore."
  $script:raDlg.Controls.Add($info)
  $script:raState = New-Object System.Windows.Forms.Label; $script:raState.Location = New-Object System.Drawing.Point(16, 108); $script:raState.Size = New-Object System.Drawing.Size(512, 24)
  $script:raState.ForeColor = [System.Drawing.Color]::FromArgb(150, 200, 255)
  $script:raState.Text = if ($v.user -and $v.token) { "Signed in as $($v.user)." } else { "Not signed in." }
  $script:raDlg.Controls.Add($script:raState)
  function New-RaBox($y, $label, $pw) {
    $l = New-Object System.Windows.Forms.Label; $l.Text = $label; $l.Location = New-Object System.Drawing.Point(16, ($y + 4)); $l.Size = New-Object System.Drawing.Size(110, 24)
    $t = New-Object System.Windows.Forms.TextBox; $t.Location = New-Object System.Drawing.Point(130, $y); $t.Size = New-Object System.Drawing.Size(240, 26)
    $t.BackColor = [System.Drawing.Color]::FromArgb(44, 44, 52); $t.ForeColor = [System.Drawing.Color]::White; $t.BorderStyle = "FixedSingle"
    if ($pw) { $t.UseSystemPasswordChar = $true }
    $script:raDlg.Controls.Add($l); $script:raDlg.Controls.Add($t); return $t
  }
  $script:raUser = New-RaBox 140 "User name" $false; $script:raUser.Text = $v.user
  $script:raPass = New-RaBox 174 "Password" $true
  $script:raPop = New-Object System.Windows.Forms.CheckBox; $script:raPop.Text = "Show pop-ups in the game (achievement unlocked, progress)"
  $script:raPop.Location = New-Object System.Drawing.Point(16, 214); $script:raPop.Size = New-Object System.Drawing.Size(512, 24); $script:raPop.Checked = ($v.popups -ne "0")
  $script:raOn = New-Object System.Windows.Forms.CheckBox; $script:raOn.Text = "Use RetroAchievements in the converted games"
  $script:raOn.Location = New-Object System.Drawing.Point(16, 240); $script:raOn.Size = New-Object System.Drawing.Size(512, 24); $script:raOn.Checked = ($v.enabled -ne "0")
  $script:raDlg.Controls.Add($script:raPop); $script:raDlg.Controls.Add($script:raOn)
  $row = New-Object System.Windows.Forms.FlowLayoutPanel; $row.Location = New-Object System.Drawing.Point(12, 330); $row.Size = New-Object System.Drawing.Size(530, 44)
  $bIn = New-Object System.Windows.Forms.Button; $bIn.Text = "Sign in"; $bIn.Width = 100
  $bOut = New-Object System.Windows.Forms.Button; $bOut.Text = "Sign out"; $bOut.Width = 100
  $bSite = New-Object System.Windows.Forms.Button; $bSite.Text = "Website (make an account)"; $bSite.Width = 200
  $bClose = New-Object System.Windows.Forms.Button; $bClose.Text = "Close"; $bClose.Width = 90
  foreach ($b in @($bIn, $bOut, $bSite, $bClose)) { $b.Height = 32; $b.FlatStyle = "Flat"; $b.FlatAppearance.BorderSize = 0; $b.BackColor = [System.Drawing.Color]::FromArgb(52, 52, 60); $b.ForeColor = [System.Drawing.Color]::White; $row.Controls.Add($b) }
  $bIn.BackColor = [System.Drawing.Color]::FromArgb(88, 101, 242)
  $script:raDlg.Controls.Add($row); $script:raDlg.AcceptButton = $bIn
  $script:raV = $v
  $bIn.Add_Click({
    $u = $script:raUser.Text.Trim(); $p = $script:raPass.Text
    if (-not $u -or -not $p) { $script:raState.Text = "Type your RetroAchievements user name and password."; return }
    $script:raState.Text = "Signing in..."; $script:raDlg.Refresh()
    $r = Invoke-RaLogin $u $p; $script:raPass.Text = ""
    if ($r.ok) { $script:raV.user = $r.user; $script:raV.token = $r.token; $script:raState.Text = "Signed in as $($r.user)."
                 try { Write-RaFile $script:raV } catch { $script:raState.Text = "Signed in, but retroachievements.ini could not be written: $($_.Exception.Message)" } }
    else { $script:raState.Text = "Not signed in: $($r.msg)" }
  })
  $bOut.Add_Click({ $script:raV.user = ""; $script:raV.token = ""; try { Write-RaFile $script:raV } catch {}; $script:raState.Text = "Signed out." })
  $bSite.Add_Click({ Start-Process "https://retroachievements.org/" })
  $bClose.Add_Click({ $script:raDlg.Close() })
  [void]$script:raDlg.ShowDialog($form)
  $script:raV.popups = if ($script:raPop.Checked) { "1" } else { "0" }; $script:raV.enabled = if ($script:raOn.Checked) { "1" } else { "0" }
  try { Write-RaFile $script:raV } catch {}
  if ($status) { $status.Text = if ($script:raV.user -and $script:raV.token) { "RetroAchievements: signed in as $($script:raV.user)." } else { "RetroAchievements: not signed in." } }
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

# ------------------------------------------------------------------ T99z99: memory cards in the console (memorycards.ini) and new cards
# memorycards.ini (gc2pc folder): slot_a= / slot_b= for every converted game and the GameCube Menu.  slot_a empty: each game's own
# saves folder.  A game's own slot B card (its Memory cards window) wins for slot B.  New cards: MemoryCards\Memory Card <n>.raw,
# formatted 2043-block card images in Dolphin's format (block 0 header, 1-2 directory, 3-4 block map; the SDK's checksums).
$script:cardsFile = Join-Path $root "memorycards.ini"
function Resolve-Card($v) {
  if (-not $v) { return "" }
  if ([System.IO.Path]::IsPathRooted($v)) { return $v }
  return (Join-Path $root ($v -replace '/', '\'))
}
function Read-CardSlots {
  $r = @{ a = ""; b = "" }
  if (Test-Path $script:cardsFile) {
    foreach ($l in [System.IO.File]::ReadAllLines($script:cardsFile)) { if ($l -like "slot_a=*") { $r.a = $l.Substring(7).Trim() } elseif ($l -like "slot_b=*") { $r.b = $l.Substring(7).Trim() } }
  } else {   # before the file exists, slot B is the GameCube Menu's launcher.cfg card_b=
    $cfg = Join-Path $root "launcher.cfg"
    if (Test-Path $cfg) { foreach ($l in [System.IO.File]::ReadAllLines($cfg)) { if ($l -like "card_b=*") { $r.b = $l.Substring(7).Trim() } } }
  }
  return $r
}
function Write-CardSlots($a, $b) {
  $lines = @("; gc2pc: the memory cards in the console, for every converted game and the GameCube Menu (paths: the gc2pc folder or full paths).",
             "; slot_a empty: slot A is each game's own saves folder.  slot_b empty: no card.  A game's own card_b= (its Memory cards window) wins for slot B.",
             "slot_a=$a", "slot_b=$b")
  [System.IO.File]::WriteAllLines($script:cardsFile, [string[]]$lines)
}
# a card into slot "a" or "b" ("" takes it out); one card is in one slot at a time
function Set-ConsoleCard($slot, $v) {
  $c = Read-CardSlots
  if ($slot -eq "a") { if ($v -and $v -eq $c.b) { $c.b = "" }; $c.a = $v } else { if ($v -and $v -eq $c.a) { $c.a = "" }; $c.b = $v }
  Write-CardSlots $c.a $c.b
}
function Card-Label($v) { if (-not $v) { return "" }; $n = Split-Path ($v -replace '/', '\') -Leaf; if ($n -match '\.raw$') { $n = $n.Substring(0, $n.Length - 4) }; return $n }
function Get-MadeCards {
  $d = Join-Path $root "MemoryCards"; if (-not (Test-Path $d)) { return @() }
  return @(Get-ChildItem $d -Filter *.raw -File | Sort-Object Name | ForEach-Object { "MemoryCards/" + $_.Name })
}
function Put16($b, $o, $v) { $b[$o] = [byte](($v -shr 8) -band 0xff); $b[$o + 1] = [byte]($v -band 0xff) }
function Put32($b, $o, $v) { $v = [uint32]$v; $b[$o] = [byte](($v -shr 24) -band 0xff); $b[$o + 1] = [byte](($v -shr 16) -band 0xff); $b[$o + 2] = [byte](($v -shr 8) -band 0xff); $b[$o + 3] = [byte]($v -band 0xff) }
# the SDK's checksum over n bytes at o (two 16-bit sums: of the words and of their complements), stored at "at"
function Card-Sum($b, $o, $n, $at) {
  $cs = 0; $ci = 0
  for ($i = 0; $i -lt $n - 1; $i += 2) { $v = ([int]$b[$o + $i] -shl 8) -bor [int]$b[$o + $i + 1]; $cs = ($cs + $v) -band 0xffff; $ci = ($ci + (0xffff - $v)) -band 0xffff }
  if ($cs -eq 0xffff) { $cs = 0 }; if ($ci -eq 0xffff) { $ci = 0 }
  Put16 $b $at $cs; Put16 $b ($at + 2) $ci
}
function New-CardImage($path) {
  $S = $script:SECTOR; $n = 2048; $b = New-Object byte[] ($S * $n); $ff = New-Object byte[] $S
  for ($i = 0; $i -lt $S; $i++) { $ff[$i] = 0xff }
  for ($k = 0; $k -lt $n; $k++) { [System.Array]::Copy($ff, 0, $b, $k * $S, $S) }
  $rnd = New-Object System.Random; for ($i = 0; $i -lt 12; $i++) { $b[$i] = [byte]$rnd.Next(256) }   # serial number
  $ticks = [decimal][math]::Floor(([DateTime]::UtcNow - [DateTime]"2000-01-01").TotalSeconds) * 40500000   # the console clock
  Put32 $b 0x0c ([math]::Floor($ticks / 4294967296)); Put32 $b 0x10 ($ticks % 4294967296)
  Put32 $b 0x14 0; Put32 $b 0x18 0; Put32 $b 0x1c 0; Put16 $b 0x20 0; Put16 $b 0x22 ($n / 16); Put16 $b 0x24 0
  Card-Sum $b 0 0x1fc 0x1fc
  for ($k = 1; $k -le 2; $k++) { Put16 $b ($k * $S + 0x1ffa) ($k - 1); Card-Sum $b ($k * $S) 0x1ffc ($k * $S + 0x1ffc) }
  for ($k = 3; $k -le 4; $k++) { [System.Array]::Clear($b, $k * $S, $S); Put16 $b ($k * $S + 4) ($k - 3); Put16 $b ($k * $S + 6) ($n - 5); Put16 $b ($k * $S + 8) 4; Card-Sum $b ($k * $S + 4) ($S - 4) ($k * $S) }
  [System.IO.File]::WriteAllBytes("$path.tmp", $b); Move-Item -LiteralPath "$path.tmp" -Destination $path
}
function New-MemoryCard {   # MemoryCards\Memory Card <n>.raw; returns its memorycards.ini value
  $d = Join-Path $root "MemoryCards"; New-Item -ItemType Directory -Force $d | Out-Null
  for ($k = 1; $k -lt 1000; $k++) { $p = Join-Path $d "Memory Card $k.raw"; if (-not (Test-Path $p)) { break } }
  New-CardImage $p
  return "MemoryCards/" + (Split-Path $p -Leaf)
}
# saves (from New-Save) into a card image: a save of the same game and name is replaced.  Returns how many went in.
function Add-ToCardImage($path, $saves) {
  $S = $script:SECTOR; $b = [System.IO.File]::ReadAllBytes($path); $nblk = [int]($b.Length / $S)
  $d1 = BE16 $b ($S + 0x1ffa); $d2 = BE16 $b (2 * $S + 0x1ffa); $dd = ($d2 - $d1) -band 0xffff
  $dir = if ($dd -ne 0 -and $dd -lt 0x8000) { 2 * $S } else { $S }; $dc = (BE16 $b ($dir + 0x1ffa))
  $b1 = BE16 $b (3 * $S + 4); $b2 = BE16 $b (4 * $S + 4); $bd = ($b2 - $b1) -band 0xffff
  $bat = if ($bd -ne 0 -and $bd -lt 0x8000) { 4 * $S } else { 3 * $S }; $bc = (BE16 $b ($bat + 4))
  $D = New-Object byte[] $S; [System.Array]::Copy($b, $dir, $D, 0, $S); $F = New-Object byte[] $S; [System.Array]::Copy($b, $bat, $F, 0, $S)
  $added = 0; $last = BE16 $F 8
  foreach ($s in $saves) {
    $g = [byte[]]$s.Bytes; $cnt = [int](($g.Length - 0x40) / $S); if ($cnt -lt 1) { continue }
    for ($e = 0; $e -lt 127; $e++) {   # the same save already there: its blocks are freed
      $o = 0x40 * $e; if ((BE32 $D $o) -eq [uint32]::MaxValue) { continue }
      $same = $true; for ($i = 0; $i -lt 6; $i++) { if ($D[$o + $i] -ne $g[$i]) { $same = $false } }; for ($i = 8; $i -lt 40; $i++) { if ($D[$o + $i] -ne $g[$i]) { $same = $false } }
      if (-not $same) { continue }
      $blk = BE16 $D ($o + 0x36); $k = BE16 $D ($o + 0x38)
      while ($k -gt 0 -and $blk -ge 5 -and $blk -lt $nblk) { $nx = BE16 $F (0x0a + 2 * ($blk - 5)); Put16 $F (0x0a + 2 * ($blk - 5)) 0; $blk = $nx; $k-- }
      for ($i = 0; $i -lt 0x40; $i++) { $D[$o + $i] = 0xff }
    }
    $free = @(); for ($blk = 5; $blk -lt $nblk -and $free.Count -lt $cnt; $blk++) { if ((BE16 $F (0x0a + 2 * ($blk - 5))) -eq 0) { $free += $blk } }
    $slot = -1; for ($e = 0; $e -lt 127; $e++) { if ((BE32 $D (0x40 * $e)) -eq [uint32]::MaxValue) { $slot = $e; break } }
    if ($free.Count -lt $cnt -or $slot -lt 0) { [System.Windows.Forms.MessageBox]::Show("'$($s.Name)' does not fit on the card (no room).", "Memory cards") | Out-Null; continue }
    $o = 0x40 * $slot; [System.Array]::Copy($g, 0, $D, $o, 0x40); Put16 $D ($o + 0x36) $free[0]; Put16 $D ($o + 0x38) $cnt
    for ($k = 0; $k -lt $cnt; $k++) {
      $nx = if ($k + 1 -lt $cnt) { $free[$k + 1] } else { 0xffff }; Put16 $F (0x0a + 2 * ($free[$k] - 5)) $nx
      [System.Array]::Copy($g, 0x40 + $k * $S, $b, $free[$k] * $S, $S); if ($free[$k] -gt $last) { $last = $free[$k] }
    }
    $added++
  }
  $nfree = 0; for ($blk = 5; $blk -lt $nblk; $blk++) { if ((BE16 $F (0x0a + 2 * ($blk - 5))) -eq 0) { $nfree++ } }
  Put16 $D 0x1ffa (($dc + 1) -band 0xffff); Card-Sum $D 0 0x1ffc 0x1ffc
  Put16 $F 4 (($bc + 1) -band 0xffff); Put16 $F 6 $nfree; Put16 $F 8 $last; Card-Sum $F 4 ($S - 4) 0
  foreach ($k in 1, 2) { [System.Array]::Copy($D, 0, $b, $k * $S, $S) }; foreach ($k in 3, 4) { [System.Array]::Copy($F, 0, $b, $k * $S, $S) }
  if ($path -notmatch '[\\/]MemoryCards[\\/]' -and -not (Test-Path "$path.before-gc2pc")) { Copy-Item -LiteralPath $path -Destination "$path.before-gc2pc" }
  [System.IO.File]::WriteAllBytes("$path.tmp", $b); [System.IO.File]::Copy("$path.tmp", $path, $true); Remove-Item -LiteralPath "$path.tmp"
  return $added
}
# after "Create a memory card": slot A, slot B or neither
function Ask-InsertCard($v, $owner) {
  $d = New-Object System.Windows.Forms.Form; $d.Text = "New memory card"; $d.Size = New-Object System.Drawing.Size(520, 200); $d.StartPosition = "CenterParent"
  $d.FormBorderStyle = "FixedDialog"; $d.MaximizeBox = $false; $d.MinimizeBox = $false; $d.BackColor = $form.BackColor; $d.ForeColor = $form.ForeColor; $d.Font = $form.Font
  $l = New-Object System.Windows.Forms.Label; $l.Location = New-Object System.Drawing.Point(16, 14); $l.Size = New-Object System.Drawing.Size(480, 60)
  $l.Text = "'$(Card-Label $v)' was made (a 2043-block card in the MemoryCards folder).`nInsert it into:"; $d.Controls.Add($l)
  $row = New-Object System.Windows.Forms.FlowLayoutPanel; $row.Location = New-Object System.Drawing.Point(12, 90); $row.Size = New-Object System.Drawing.Size(490, 44)
  $script:insPick = ""
  foreach ($c in @(@("Slot A", "a"), @("Slot B", "b"), @("Neither", ""))) {
    $btn = New-Object System.Windows.Forms.Button; $btn.Text = $c[0]; $btn.Tag = $c[1]; $btn.Width = 140; $btn.Height = 32; $btn.FlatStyle = "Flat"; $btn.FlatAppearance.BorderSize = 0
    $btn.BackColor = $(if ($c[1]) { [System.Drawing.Color]::FromArgb(88, 101, 242) } else { [System.Drawing.Color]::FromArgb(52, 52, 60) }); $btn.ForeColor = [System.Drawing.Color]::White
    $btn.Add_Click({ $script:insPick = [string]$this.Tag; $this.FindForm().Close() }); $row.Controls.Add($btn)
  }
  $d.Controls.Add($row); [void]$d.ShowDialog($owner)
  if ($script:insPick) { Set-ConsoleCard $script:insPick $v }
  return $script:insPick
}
# the Slot A / Slot B buttons: a menu of the cards
function Show-SlotMenu($slot, $button) {
  $m = New-Object System.Windows.Forms.ContextMenuStrip
  $c = Read-CardSlots; $cur = if ($slot -eq "a") { $c.a } else { $c.b }
  $first = if ($slot -eq "a") { "The games' own saves (no card)" } else { "Empty" }
  $it = $m.Items.Add($first); $it.Tag = ""; if (-not $cur) { $it.Checked = $true }
  foreach ($v in (Get-MadeCards)) { $it = $m.Items.Add((Card-Label $v)); $it.Tag = $v; if ($v -eq $cur) { $it.Checked = $true } }
  $it = $m.Items.Add("Other memory card image..."); $it.Tag = "?"
  $script:slotMenuSlot = $slot
  $m.Add_ItemClicked({ param($s, $e)
    $v = [string]$e.ClickedItem.Tag
    if ($v -eq "?") {
      $f = New-Object System.Windows.Forms.OpenFileDialog; $f.Title = "Pick a memory card image"; $f.Filter = "GameCube memory card (*.raw;*.gcp)|*.raw;*.gcp|All files (*.*)|*.*"
      if ($f.ShowDialog() -ne "OK") { return }; $v = $f.FileName }
    Set-ConsoleCard $script:slotMenuSlot $v; Refresh-Cards })
  $m.Show($button, (New-Object System.Drawing.Point(0, $button.Height)))
}


function Show-MemoryCards($g) {
  if (-not $g -or -not $g.Built -or -not $g.Dir) { [System.Windows.Forms.MessageBox]::Show("Select a converted game first.", "gc2pc") | Out-Null; return }
  $script:mGame = $g; $script:mIni = Get-GameIni $g
  if (-not (Test-Path $script:mIni)) { [System.Windows.Forms.MessageBox]::Show("No settings file yet - start the game once.", "gc2pc") | Out-Null; return }
  $script:mDlg = New-Object System.Windows.Forms.Form
  $script:mDlg.Text = "Memory cards - $($g.Name)"; $script:mDlg.Size = New-Object System.Drawing.Size(980, 600); $script:mDlg.StartPosition = "CenterParent"
  $script:mDlg.BackColor = $form.BackColor; $script:mDlg.ForeColor = $form.ForeColor; $script:mDlg.Font = $form.Font
  $top = New-Object System.Windows.Forms.FlowLayoutPanel; $top.Dock = "Top"; $top.Height = 122; $top.Padding = New-Object System.Windows.Forms.Padding(8, 6, 8, 0)
  $l1 = New-Object System.Windows.Forms.Label; $l1.AutoSize = $true; $l1.Margin = New-Object System.Windows.Forms.Padding(0, 8, 6, 0); $l1.Text = "Slot B card:"
  $script:mPath = New-Object System.Windows.Forms.TextBox; $script:mPath.Width = 470; $script:mPath.ReadOnly = $true
  $script:mPath.BackColor = [System.Drawing.Color]::FromArgb(34, 34, 40); $script:mPath.ForeColor = [System.Drawing.Color]::White
  $script:mPath.Text = [string]((Read-IniPairs $script:mIni)[0]["card_b"])
  $bFile = New-Object System.Windows.Forms.Button; $bFile.Text = "Dolphin card file..."; $bFile.Width = 150
  $bDir = New-Object System.Windows.Forms.Button; $bDir.Text = ".gci folder..."; $bDir.Width = 110
  $bEject = New-Object System.Windows.Forms.Button; $bEject.Text = "No card"; $bEject.Width = 80
  $l2 = New-Object System.Windows.Forms.Label; $l2.AutoSize = $true; $l2.ForeColor = [System.Drawing.Color]::FromArgb(170, 170, 180)
  $l2.Text = "Left: slot B (only this game's saves; a Dolphin card is never changed by a game).  Right: slot A (the card in slot A, or the game's own saves folder)."
  # T99z99: the cards in the console (every game): create one, put cards into slot A / slot B
  $script:mConsole = New-Object System.Windows.Forms.Label; $script:mConsole.AutoSize = $true; $script:mConsole.Margin = New-Object System.Windows.Forms.Padding(0, 8, 6, 0)
  $script:mConsole.ForeColor = [System.Drawing.Color]::FromArgb(150, 200, 255)
  $bNew = New-Object System.Windows.Forms.Button; $bNew.Text = "Create a memory card..."; $bNew.Width = 190
  $bSlotA = New-Object System.Windows.Forms.Button; $bSlotA.Text = "Slot A card..."; $bSlotA.Width = 120
  $bSlotB = New-Object System.Windows.Forms.Button; $bSlotB.Text = "Slot B card..."; $bSlotB.Width = 120
  foreach ($c in @($script:mConsole, $bNew, $bSlotA, $bSlotB, $l1, $script:mPath, $bFile, $bDir, $bEject, $l2)) { $top.Controls.Add($c) }
  $top.SetFlowBreak($bSlotB, $true); $top.SetFlowBreak($bEject, $true)
  $l1.Text = "This game's own slot B card:"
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
  foreach ($b in @($bNew, $bSlotA, $bSlotB, $bFile, $bDir, $bEject, $bCopy, $bImport, $bOpen, $bClose)) { $b.Height = 30; $b.FlatStyle = "Flat"; $b.FlatAppearance.BorderSize = 0; $b.BackColor = [System.Drawing.Color]::FromArgb(52, 52, 60); $b.ForeColor = [System.Drawing.Color]::White }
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
  $bNew.Add_Click({   # T99z99
    try { $v = New-MemoryCard } catch { [System.Windows.Forms.MessageBox]::Show("The memory card could not be made: $($_.Exception.Message)", "Memory cards") | Out-Null; return }
    [void](Ask-InsertCard $v $script:mDlg); Refresh-Cards
  })
  $bSlotA.Add_Click({ Show-SlotMenu "a" $this })
  $bSlotB.Add_Click({ Show-SlotMenu "b" $this })
  $bCopy.Add_Click({ Copy-ToSlotA })
  $bImport.Add_Click({
    $d = New-Object System.Windows.Forms.OpenFileDialog; $d.Title = "Pick .gci save files"; $d.Filter = "GameCube save (*.gci)|*.gci|All files (*.*)|*.*"; $d.Multiselect = $true
    if ($d.ShowDialog() -ne "OK") { return }
    $saves = @(); foreach ($f in $d.FileNames) { try { $b = [System.IO.File]::ReadAllBytes($f); if ($b.Length -ge 0x40) { $saves += (New-Save $b "file") } } catch {} }
    Write-SlotA $saves
  })
  $bOpen.Add_Click({ if ($script:mCardA) { Start-Process explorer.exe "/select,`"$script:mCardA`""; return }   # T99z99: the card in slot A
    $s = Join-Path $script:mGame.Dir "saves"; New-Item -ItemType Directory -Force $s | Out-Null; Start-Process explorer.exe $s })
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
  $cs = Read-CardSlots; $script:mCardA = Resolve-Card $cs.a; if ($script:mCardA -and -not (Test-Path -LiteralPath $script:mCardA -PathType Leaf)) { $script:mCardA = "" }   # T99z99
  $bsrc = if ($script:mPath.Text) { $script:mPath.Text } else { Resolve-Card $cs.b }
  $script:mConsole.Text = "Cards in the console (every game):  slot A: " + $(if ($cs.a) { Card-Label $cs.a } else { "the games' own saves" }) + "   slot B: " + $(if ($cs.b) { Card-Label $cs.b } else { "empty" })
  $a = @()
  try { if ($script:mCardA) { $a = @(Read-CardImage $script:mCardA | Where-Object { $_.Id -eq $id }) } else { $a = @(Read-GciFolder (Join-Path $script:mGame.Dir "saves") "A" | Where-Object { $_.Id -eq $id }) } }
  catch { [System.Windows.Forms.MessageBox]::Show($_.Exception.Message, "Memory cards") | Out-Null }
  Fill-CardList $script:mA $a
  $b = @()
  try { $b = @(Read-SlotB $bsrc | Where-Object { $_.Id -eq $id }) } catch { [System.Windows.Forms.MessageBox]::Show($_.Exception.Message, "Memory cards") | Out-Null }
  # what the game itself saved to slot B (kept beside the card, in saves_slotB) replaces the card's copy of that save
  foreach ($w in @(Read-GciFolder (Join-Path $script:mGame.Dir "saves_slotB") "B" | Where-Object { $_.Id -eq $id })) { $b = @($b | Where-Object { $_.Name -ne $w.Name }) + $w }
  Fill-CardList $script:mB $b
  $script:mA.Columns[0].Text = $(if ($script:mCardA) { "Slot A ($(Card-Label $script:mCardA)): $($a.Count) save(s)" } else { "Slot A: $($a.Count) save(s)" })
  $script:mB.Columns[0].Text = $(if ($bsrc) { "Slot B ($(Card-Label $bsrc)): $($b.Count) save(s) for $id" } else { "Slot B: no card" })
}
function Write-SlotA($saves) {
  if (-not $saves.Count) { return }
  if ($script:mCardA) {   # T99z99: a card is in slot A: the saves go onto the card
    $ok = @(); foreach ($s in $saves) { if ($s.Id -ne [string]$script:mGame.Id) {
        $r = [System.Windows.Forms.MessageBox]::Show("'$($s.Name)' belongs to game $($s.Id), not $($script:mGame.Id). Copy anyway?", "Memory cards", "YesNo", "Warning"); if ($r -ne "Yes") { continue } }
      $ok += $s }
    if (-not $ok.Count) { return }
    $old = @(Read-CardImage $script:mCardA); $dup = @($ok | Where-Object { $x = $_; @($old | Where-Object { $_.Id -eq $x.Id -and $_.Name -eq $x.Name }).Count -gt 0 })
    if ($dup.Count) { $r = [System.Windows.Forms.MessageBox]::Show("The card in slot A already has $($dup.Count) of these save(s). Replace them?", "Memory cards", "YesNo", "Question"); if ($r -ne "Yes") { $ok = @($ok | Where-Object { $dup -notcontains $_ }) } }
    $n = 0; try { $n = Add-ToCardImage $script:mCardA $ok } catch { [System.Windows.Forms.MessageBox]::Show("The card could not be written: $($_.Exception.Message)", "Memory cards") | Out-Null }
    Refresh-Cards
    if ($n) { [System.Windows.Forms.MessageBox]::Show("$n save(s) copied to the card in slot A ($(Card-Label $script:mCardA)).", "Memory cards") | Out-Null }
    return
  }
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
