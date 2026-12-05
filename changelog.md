## v1.3.1
- The macOS build is back now that Jukebox 3.9.1 supports macOS again!
- You can now choose whether pitch shifting applies to just OBS, or both OBS and your game. With **Just OBS**, pitch shifts from other mods go to OBS and the game plays at normal pitch.
- Made OBS update notification more clear that it won't bother you again when you hit "No"
- Minor security + QOL fixes
- Bumped Jukebox to 3.9.1
- **Bumped Geode to v6.1.0**

## v1.3.0
- Updated for GD 2.2091 and Geode v6.0.0. If you intend on staying on 2.2081, keep using OBS Jukebox v1.2.5
- Moved the position of the "Game/OBS" button under the Play button, to better fit the layout of the new pause menu
- Reoptimized the OBS plugin to use significantly less CPU. Sped up communication between GD and OBS by over 7x
- Fixed a bug surrounding the timing of music cutting out when entering/exiting levels
- Bumped Jukebox to 3.9.0. Jukebox does not yet support macOS on the latest release of Geode. The macOS build of OBS Jukebox will come back once it does

## v1.2.5
- Fixed an issue where the OBS plugin would play slightly out of sync with the game on certain types of audio files
- Improvements to OBS following pitch shifters. In some rare cases, a song could drop to near silence after changing the pitch shift
- After a Geometry Dash update, OBS tells you when OBS Jukebox for the new version is out
- Bumped miniaudio to 0.11.26

## v1.2.4
- One-click updates on Windows and macOS: OBS Jukebox checks for a new version once per launch and can install it for you. Change this under Settings > Updates
- OBS follows speedhacks up to 16x, including very slow ones; it used to stop at 0.25x and 4x
- OBS applies other mods' pitch shifters to music and sound effects in the same order as the game, building on @ethanrjs's pitch shifter support. Turn off Pitch shift the OBS song in settings to keep a different OBS song at its normal pitch
- OBS's source properties show the plugin version
- Major performance upgrades
- Bumped Geode to 5.11.2
- Now requires Node IDs from Geode's mod list. The setup doesn't install it, and the mod won't load without it
- The Windows setup no longer has "Update game mod only"; it always installs the mod and the OBS plugin together

## v1.2.3
-  Level editor support
- Less notification spam
- Less background work during gameplay
- Fixed the macOS installer refusing to install properly
- The installer can now undo installs made by earlier versions
- Fixed a Jukebox warning in the Geode log on every launch
- OBS refuses more kinds of network paths for safety
- The OBS plugin now asks you to update the mod if it’s paired with a v1.0 mod

Pretty much all of these were done thanks to @navinor, I appreciate the contributions so much! Mod is far more stable and polished than it was just a few days ago.

## v1.2.2
- Fixed a crash when opening a second Jukebox menu
- Fixed OBS checkboxes disappearing and false "OBS download failed" errors
- OBS now plays menu music and other music outside levels, and switches back to menu music more smoothly
- Smoother OBS audio: fewer clicks and crackles, better sync, and no cutting out during brief freezes
- OBS no longer shows the last level's name and attempt count after you leave it
- OBS only plays songs from local files

## v1.2.1
- OBS audio recovers on its own if it stops while the game is still playing
- Fixed a rare audio edge case

## v1.2.0
- Play no longer gets stuck when your OBS song isn't downloaded or you're offline; OBS plays the game song instead
- Smoother OBS audio with song triggers and song changes, with less background work
- Fixed a crash after updating Jukebox
- Jukebox list fixes: no OBS checkbox on "Download nongs" rows, and no flicker when changing the game song
- The offset setting now shows which level it applies to
- Song and level names with special characters show correctly in OBS
- Very long file paths now show a message
- Multiple GD instances no longer fight over OBS
- Fixed SFX with surround sound, and doubled audio when the source is in more than one scene
- Installer and uninstaller improvements: adding GD Sounds to scenes is optional, admin rights are only requested when needed, and installing works when OBS is minimized to the tray
- Mac: the plugin is less likely to be blocked by macOS security
- Linux: the installer checks for the right Jukebox version

## v1.1.0
- Better support for Song and Edit Song triggers, including multiple music channels, volume changes and fades
- Fixed audio sync issues and long OBS songs stopping after pausing
- Better SFX capture when in-game SFX are muted
- Improved installers, compatibility checks and save data
- Experimental Linux support through Proton
- Experimental macOS support for Apple Silicon

## v1.0.0
- Initial release.
