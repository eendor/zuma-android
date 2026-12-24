# Zuma for Android

Two standalone Android ports (ARM64 and 32-bit ARM) built by statically recompiling the original x86 game logic to C and compiling it with the Android NDK. The games use Vulkan for rendering and have separate icons, profiles and saves.

## Install

Download the APK for each game you want to play. Both can be installed on the same phone. The build archive is only needed for development.

| Game | Most phones (64-bit) | Older 32-bit phones | Package |
| --- | --- | --- | --- |
| Zuma Deluxe | [ZumaDeluxe-arm64.apk](https://github.com/eendor/zuma-android/releases/latest/download/ZumaDeluxe-arm64.apk) | [ZumaDeluxe-armv7.apk](https://github.com/eendor/zuma-android/releases/latest/download/ZumaDeluxe-armv7.apk) | `org.zuma.deluxe.recomp` |
| Zuma’s Revenge | [ZumasRevenge-arm64.apk](https://github.com/eendor/zuma-android/releases/latest/download/ZumasRevenge-arm64.apk) | [ZumasRevenge-armv7.apk](https://github.com/eendor/zuma-android/releases/latest/download/ZumasRevenge-armv7.apk) | `org.zuma.revenge.recomp` |

Requires Android 8.0 or later and Vulkan 1.0 support. Use the 64-bit APK unless Android says the app is not compatible with your phone; some budget phones (for example many Android Go models) only run 32-bit apps, and those need the armv7 APK. Open the downloaded APK on the phone and follow Android’s installation prompts. These are debug-signed builds.

**Already have an earlier copy?** Install the APK over the existing app and choose **Update**. Uninstalling removes local saves.

[Release notes](https://github.com/eendor/zuma-android/releases/latest) · [SHA-256 checksums](https://github.com/eendor/zuma-android/releases/latest/download/SHA256SUMS.txt)

Touch to aim and release to shoot. The on-screen keyboard handles player names.

Since APK version 0.1.4, you can tap the frog to swap balls when 3D acceleration is enabled, or tap with two fingers. Touch with three fingers to switch between fullscreen stretch and the original 4:3 proportions. Each game remembers the setting. Deluxe uses a 640×480 playfield and Revenge uses 800×600, scaled to fit the screen.

## Current status

Version 0.1.8 (December 25, 2026) fixes clouds on the Zuma's Revenge map that could still cover the zone being played ([#7](https://github.com/eendor/zuma-android/issues/7)), and stops the frog from turning when it is tapped to swap balls, in both games ([#8](https://github.com/eendor/zuma-android/issues/8)). These two fixes have not been tested on a phone.

Version 0.1.7 (December 23, 2026) fixed a stall in Zuma's Revenge that could leave a level without moving balls after **Continue** ([#5](https://github.com/eendor/zuma-android/issues/5)); the reporter confirmed the fix. If balls still don't move, the game saves `ZumasRevenge-state.txt` in the phone's Download folder when Android allows it; attach it to a new issue.

The 32-bit (armeabi-v7a) builds added December 16, 2026 pack the game's memory into a smaller block that fits a 32-bit app, sized to the memory the phone has free. They boot, render and play music in a 32-bit ARM Android emulator but have not yet been tested on a physical 32-bit phone. Reports from 32-bit phones are welcome.

Zuma Deluxe 0.1.3 (December 16, 2026) gives Deluxe the same full guest heap Revenge already had. Deluxe previously kept a smaller heap and could close after several games in one session; Revenge is unchanged at 0.1.2.

The December 15, 2026 refresh of v1.0.0 (APK version 0.1.2) includes fixes for thread-owned Windows message queues and cross-thread message dispatch, addressing the queue inconsistency observed in the recurring Revenge mid-game exit. It also includes CPU-flag, SIMD, locale and heap compatibility corrections. All six regression tests pass. The patched Revenge test build reached level 6 on a physical Android device; the temporary crash instrumentation is excluded from the release APKs. Longer sessions and other devices still need validation. Occasional frame-rate drops remain under investigation. Install over the existing version to retain saves.

Both games have been tested on a Mali-G76 phone with a 60 Hz screen and on an itel P70 (PowerVR GE8320). Gameplay, touch controls, music and sound effects worked in testing. Deluxe ran around 58–60 FPS. Revenge reached 60 FPS in some scenes and ran slower in others. Revenge can take about a minute to load, particularly on first launch. The large Revenge APK contains PNG versions of the game’s JPEG 2000 images.

Progress is stored locally. Steam features are unavailable. Deluxe uses a two-second fallback if shutdown stalls. Testing covered early gameplay and level completion.

If a game closes unexpectedly, [report the issue](https://github.com/eendor/zuma-android/issues/new) with the game name, app version, phone model, Android version and the last screen you saw. Mention whether it was a fresh installation or an update.

## Build on Windows

Use PowerShell 7, Python 3.11 or newer, a JDK with `JAVA_HOME` set, Android SDK platform 35, build tools 35.0.0 and NDK r28c. Set `ANDROID_HOME` and `ANDROID_NDK_HOME` or pass `-Sdk` and `-Ndk` to the build script.

Clone this repository, then extract [Zuma-build-inputs.zip](https://github.com/eendor/zuma-android/releases/latest/download/Zuma-build-inputs.zip) into the repository root. It supplies the two game data folders, exported images, translated C and codec inputs under `port/work`. The supplied translations allow builds without IDA.

```powershell
python -m pip install capstone==5.0.9 pefile==2024.8.26 Pillow==11.3.0
./port/build.ps1 -Id zd
./port/build.ps1 -Id zr
```

Add `-Abi armeabi-v7a` to either command for the 32-bit build (`*-armv7.apk`); it uses separate object and package folders, so both ABIs can be built side by side.

The scripts place the APKs in `port/` and use the local Android debug keystore. A local build signed with a different key cannot update a release installation in place.

To regenerate the C from the supplied export, run `./port/lift.ps1 -Id zd` or `./port/lift.ps1 -Id zr` before building. This replaces that game’s generated source directory. Creating a new export with `port/export.ps1` requires IDA and its Python integration.

After building both games, connect a phone with USB debugging enabled and run `./port/tools/test-vulkan.ps1` to check rendering offscreen. The test checks texture uploads, vertex colors, frame presentation and display recreation without launching the games. Use `-Device` to choose a specific ADB serial.

## Project files

- `port/android` contains the Android activity, touch and keyboard integration, and launcher icons.
- `port/recomp` contains the translator, Win32 compatibility layer, Vulkan renderer and audio runtime.
- `port/tools` contains the export and asset preparation tools.
- `port/third_party` contains the audio dependencies and their license notices.

The games and artwork belong to their respective owners. This is an unofficial port.
