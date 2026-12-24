# tkdr-recomp for Android

**This repository is the Android version of [tkdr-recomp](https://github.com/gasparegas/tkdr-recomp).**
The same runtime, built for Android with the NDK: SDL2 and the GPU renderer run
on **OpenGL ES 3.0**, the on-screen pad provides touch controls, and controllers
(Bluetooth / USB / built-in gamepads) are picked up through SDL's joystick and
HIDAPI layers.

The APK contains code only. Like every other build of this project, it ships no
game data: it reads the user's own data files (`image.bin` and `tekken_dr.iso`)
from its app data folder on the device — see [Game data files on the device](#game-data-files-on-the-device).

## What is in here for Android

| Path | Purpose |
|---|---|
| `CMakeLists.txt` | `if(ANDROID)` branch: builds SDL2 from `third_party/SDL`, the runtime, the generated game code and ImGui as `libmain.so` |
| `runtime/android/android_main.c` | `SDL_main` entry for SDLActivity, stdio -> logcat (tag `tkdr`), Back-button JNI hook |
| `runtime/main.c` | Android uses the app's external files directory as working directory |
| `runtime/frontend.c` | GLES 3.0 context, fullscreen window, orientation changes, pause/resume audio, desktop-only code excluded |
| `runtime/ui/ui.cpp` | settings scaled to the display density, **On-screen controls** setting (Auto / On / Off), **Show FPS** setting, Back toggles settings, Exit button |
| `android/` | Gradle project (AGP 8.7, `minSdk 26`), `TkdrActivity` (SDLActivity subclass), manifest |
| `tools/build_ffmpeg_android.sh` | FFmpeg H.264 decoder for `arm64-v8a` and `x86_64` (NDK clang) |

## Requirements (PC)

- Android SDK, NDK r27 (`27.2.12479018`), CMake 3.22.1, platform `android-35`
  (point `android/local.properties` at your SDK)
- JDK 17 and Gradle 8.7+ (tested with 8.9)
- Git Bash + `make` on Windows (for FFmpeg's `configure`)
- The generated game code in `build/gen` from your own data, as for the other
  targets (see the main `README.md`)

## Build

```sh
# 1. FFmpeg H.264 decoder for Android (from Git Bash on Windows)
ANDROID_NDK_ROOT=/path/to/ndk/27.2.12479018 sh tools/build_ffmpeg_android.sh

# 2. the APK (both ABIs; or add -Pabi=arm64-v8a for phone only)
cd android && gradle assembleDebug
# -> android/app/build/outputs/apk/debug/TKDR_Android_0.3.1.apk
```

The APK is named `TKDR_Android_<versionName>.apk`, using the `versionName` from
`android/app/build.gradle` (shown here with version `0.3.1`).

## Install

```sh
adb install -r android/app/build/outputs/apk/debug/TKDR_Android_0.3.1.apk
```

### Game data files on the device

The APK contains no game data. Before the first launch, two files of your own
must be in the app's data directory **`/sdcard/Android/data/org.tkdr.recomp/files/`**:

| File | What it is |
|---|---|
| `image.bin` | the generated data image from your own build output (`build/gen/image.bin`) |
| `tekken_dr.iso` | your own disc image |

```sh
adb shell mkdir -p /sdcard/Android/data/org.tkdr.recomp/files
adb push build/gen/image.bin /sdcard/Android/data/org.tkdr.recomp/files/image.bin
adb push <your disc image>   /sdcard/Android/data/org.tkdr.recomp/files/tekken_dr.iso
```

The file names must be exactly these. The directory is the app's external
files folder, so the files survive reinstalling the APK, but they are removed
by "Clear storage" or uninstalling the app.

Then launch **tkdr**. Logs go to logcat: `adb logcat -s tkdr SDL`.

## Troubleshooting

- **App closes right after opening** — almost always a missing data file. If
  `image.bin` is not in the data directory above, the app exits at startup and
  `adb logcat -s tkdr` shows `image.bin: No such file or directory`; if
  `tekken_dr.iso` is missing it logs `tekken_dr.iso not found in the data
  directory` and stops at the disc read. Push the two files (see above) and
  start it again.
- **No sound / app pauses when switched away** — expected: audio is suspended
  while the app is in the background and resumes when it returns.
- **Other crashes** — `adb logcat -s tkdr SDL` includes the native log and the
  Android crash trace (`FATAL EXCEPTION` / `DEBUG`).

## Controls on Android

- **Touch**: first touch shows the on-screen pad (d-pad, face buttons, L/R,
  Start/Select, **≡** = settings). Portrait: game on top, pad below; landscape:
  pad over the sides. The device can rotate freely.
- **On-screen controls on/off**: **≡** (or Back) -> *Input* -> **Touch controls**:
  *Auto (show on first touch)*, *On*, *Off*; also the opacity slider. Saved to
  `ms0/tkdr-touch.cfg` and used on the next launch.
- **Controllers**: connect a gamepad (Bluetooth or USB). They work in-game right
  away with the standard layout (d-pad/left stick, face buttons, L/R, Start/Select),
  and appear in *Input* as `N controller(s) connected` with per-device rebinding
  and SOCD modes. The phone's accelerometer is deliberately **not** treated as
  a joystick.
- **Back gesture / Back button**: opens and closes the settings; *About -> Exit
  game* leaves the app.
- **Video / Textures** tabs are the same as on desktop (renderer, internal
  resolution 1x-4x, **Show FPS** overlay, texture packs in `textures/` under
  the data dir). The FPS setting is saved in `ms0/tkdr-video.cfg` and used on
  the next launch.

## Notes

- `arm64-v8a` is for phones; `x86_64` is only for the Android emulator.
- Performance depends on the phone's GPU; start at 1x and raise the internal
  resolution in *Video*.
- Movies need the H.264 decoder from `tools/build_ffmpeg_android.sh`
  (`third_party/ffmpeg/android-<abi>/`).
- The upstream build (`tools/build.sh --native/--web`) is unchanged.

## Ad-hoc networking

The PSP ad-hoc stack (`sceNetAdhocctl`, `sceNetAdhocMatching`, PDP/PTP) is
emulated in `runtime/hle/net.c` on top of a tiny UDP relay
(`tools/adhoc_relay.py`) that groups clients by the game's ad-hoc group name and
forwards their datagrams (no game data is stored; only packets in memory).

Run the relay on any PC reachable by all players (LAN or internet):

```sh
python3 tools/adhoc_relay.py 24242
```

and point each game at it with a file `tkdr-net.cfg` next to `image.bin`
(`/sdcard/Android/data/org.tkdr.recomp/files/tkdr-net.cfg`):

```
relay=<relay host>:<port>
```

Status: the complete flow works between two clients on the same relay: Battle
Lobby group join and peer list, matching HELLO / challenge / accept, the PTP
lobby negotiation, the game's own ad-hoc group switch for the match, and the
PDP in-match channel (character select, stage select and a synchronized,
playable fight). The two Android emulator instances are very slow with software
rendering, so the fight itself runs at a low frame rate there; real devices are
much faster. Set `debug=1` in `tkdr-net.cfg` (on its own line) to log the lobby
state machine and PTP/Matching traffic to logcat.
