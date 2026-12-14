AMPEDUP! - WINDOWS

Options > Graphics includes up to 6x resolution, NVIDIA DLAA, DLSS Performance,
FSR Performance, motion blur and rider-focused depth of field. Native rendering
is the default, with the two effects off. DLSS and DLAA need a supported RTX GPU.

Requirements: 64-bit Windows 10/11, a Vulkan-capable GPU and current driver,
about 6 GB of free space for installation and compilation, and your matching
European multilingual retail disc. Setup verifies all 610 files by path, size
and SHA-256. A repacked XISO works when all retail files are intact. When
using extract-xiso to repack a folder, use -m -c to preserve its executables.
The reference image has SHA-256
1DCAF6F4C5385B90987A0DB33CBC34ED408982995DFE3A5B68DCFAD70CA91CB0.

1. Open Setup-AMPEDUP.exe. Select your matching ISO and installation folder,
   choose whether to create desktop shortcuts for direct play and settings, and press Install. The folder
   must not already exist; Browse chooses a parent and appends 'AMPEDUP'.
   For now, use short ASCII-only image and installation paths without commas.
   The public setup builds the game from your disc, which takes several minutes.
   The online setup needs internet access to download the build tools. The
   all-in-one setup can run offline.
2. Play AMPEDUP! starts the game directly. AMPEDUP! Settings opens the launcher.
   Open Graphics, adjust the Display and Quality tabs, and select Save. Your
   next launch uses those choices. Cancel discards edits made in the dialog.
   Choose Create TV play and settings shortcuts there to add both shortcuts later.
3. Choose Game language and press Play. The launcher remembers your selection.
   In RecompLauncher, choose Game language in the AMPEDUP! settings.

From the main menu, open F1 (or View + Menu) > Performance > Run Snow Summit
check for a repeatable 30-second test. Copy report shares its results via the
clipboard. Record a live run measures ordinary riding. Press F8 to mark a hitch
and return to Performance after 30 seconds to see the result.

F1 or Xbox View/Back + Menu/Start opens the graphics settings. The default
profile uses 16:9, 4x internal resolution, 16x anisotropic filtering, CRT
scanlines and a 60 FPS guest-flip cap. Anti-aliasing starts off; FXAA and SMAA
are available. If a setting needs a restart, choose Yes to apply it now or No
to cancel the change. In the resolution prompt, use left/right to choose
the scale and up/down to choose No or Yes. Restarting loses unsaved progress.
Choose Quit Game at the bottom of settings and press the select button again
to exit.

To match the monitor to the frame cap, open Options > Graphics, turn on
Fullscreen and Match fullscreen Hz, and choose your FPS cap. VSync starts on.
Changing VSync asks to restart. Leaving fullscreen restores the desktop rate.

For custom music, open Options > Soundtracks and press Y or Ctrl. Select
a folder with MP3, FLAC, WAV, or Ogg Vorbis files. After restart it appears
as a genre. Toggle it with X, then accept with A and use Save As Defaults.

Saves, settings and logs are in the installed folder's profile subfolder.
For standalone updates, use the launcher's Updates button to open the latest
release and download Update-AMPEDUP.exe. Select your existing installation
folder and press Update. A healthy installation does not need the ISO again.
Close the game before updating. Launcher, documentation and release media
updates reuse your verified game build. Changes to the game itself and the
first upgrade from 0.9.6 require a local rebuild, which can take several
minutes. Build tools are cached for later updates. Your saves, settings and
custom music stay in place in both cases.
If an update is interrupted, start the launcher or run the updater again to
recover. Changed program files are backed up in a .ampedup-update-*
folder; keep it if recovery reports a problem. RecompLauncher installations
must be updated through RecompLauncher instead of the standalone updater.

Alpine Edition is optional and starts off. In RecompLauncher, use the Alpine
Edition settings and press Play. In AMPEDUP! Settings, use Graphics > Alpine,
save your choices and start the game. The included pack installs locally on
the first enabled launch. Potato Mode suspends it without erasing your choices.
Switch Alpine off to restore your usual graphics. To remove the pack, close
the game, open AMPEDUP!.exe without --play and choose Visual packs > Remove.
Open Mods Folder shows the local files. Copying arbitrary ZIPs there does not
install them. Only verified AMPEDUP! packs are supported.

Back up profile before moving or removing the installation. The profile is not
automatically imported from a previous diagnostic build. To uninstall, close
the game, back up profile if desired, delete the installation folder and its
desktop shortcut. A failed installation leaves its incomplete destination for
inspection; choose a new destination or remove it manually.

The game remains experimental. CRT scanlines affect the final game image
including video and the game's HUD; the host settings overlay is not filtered.
Some video paths may not yet preserve their original aspect. No guarantee of
60 displayed FPS or support for HDR and all game modes is made.

This product includes software developed by in <in@fishtank.com>.
See the notices folder for third-party notices and licences. The release
source and build instructions are at https://github.com/AMPEDUP-2001/AMPEDUP.
