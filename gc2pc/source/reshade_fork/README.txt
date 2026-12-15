gc2pc's ReShade build (T99z90)

What it is
  ReShade 6.8.0 by crosire (https://github.com/crosire/reshade, tag v6.8.0, commit 18deaa52), built from source with full
  add-on support, 64-bit.  ReShade's licence (BSD 3-clause) allows this; its LICENSE.md is kept next to the build
  (dlss_setup\ReShade-LICENSE.md) and in each game's reshade-shaders\Licenses\ after DLSS Setup.

gc2pc's changes (Build-ReShade.ps1 makes them; nothing else is changed)
  1. source\runtime_update_check.cpp: no online update check.  gc2pc pins its ReShade version, and a game never goes
     online for ReShade.
  2. res\version.rc2: the file description ends with "(gc2pc build)", so DLSS Setup and the logs can tell it from an
     official ReShade.
  The add-on API stays 6.8.0's: DLSS5-Feeder and RenoDX DLSS5 are built against it.

How to build
  DLSS Setup builds it by itself when gc2pc\dlss_setup\ReShade64.dll is missing.  By hand:
    powershell -ExecutionPolicy Bypass -File source\reshade_fork\Build-ReShade.ps1
  Needs Git, Python 3 and Visual Studio 2022 (or its Build Tools) with C++ - the converter installs them.  The source goes
  to gc2pc\build\reshade_fork\, the result to gc2pc\dlss_setup\ (ReShade64.dll, ReShade-LICENSE.md, ReShade-build.txt).
  "Make Portable 3.bat" puts dlss_setup\ into the portable package when it exists.
