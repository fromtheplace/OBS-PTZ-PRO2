# PTZ Pro 2 Joystick Control (OBS plugin)

A dock for OBS Studio (Windows) that drives a **Logitech PTZ Pro 2 (V-U0035)** over standard UVC,
with a USB joystick. It does not use VISCA or IP, it talks to the camera the same way Logitech's
own software does (DirectShow `IAMCameraControl`), and it can run while OBS is using the camera.

## Features
- Dock with 8-way pad, home, zoom in/out, autofocus toggle, **manual focus slider with -/+ buttons**, speed slider
- 8 presets (left-click recall, right-click save/clear)
- Any generic USB joystick (WinMM): pan/tilt/zoom axes, POV hat, buttons
- "Learn" buttons for axes and buttons, live axis/button readout, dead zone, curve, invert
- Settings are stored per user in OBS's plugin config folder

## Get the Windows build without installing anything (GitHub Actions)
1. Create a new empty repository on github.com and upload the contents of this folder
   (keep the `.github` folder).
2. Open the **Actions** tab, pick **Build Windows plugin**, and run it (or just push).
3. When it finishes, download the artifact. It contains a `.zip` and an installer `.exe`.
4. Close OBS, run the installer (or unzip into `C:\Program Files\obs-studio\`), start OBS.
5. **View -> Docks -> PTZ Pro 2 Control**.

## Build locally (Visual Studio 2022 + CMake)
```
cmake --preset windows-x64
cmake --build --preset windows-x64
```

## First-run checklist
1. Plug in the camera **and its power adapter**. Pick it in the dock and press **Connect**.
2. Hold an arrow. If it moves the wrong way, open *Joystick and settings* and tick
   "flip pan" / "flip tilt".
3. In settings, choose your joystick, then use **Learn** for Pan, Tilt and Zoom
   (twist-zoom sticks usually use R). Use **Invert** if a direction is backwards.
4. Assign buttons: click a row, press the physical button. Hold the *Save modifier* button and press
   a preset button to store a preset from the joystick.

## How pan/tilt works (v1.1)
The PTZ Pro 2 ignores absolute pan/tilt positions through DirectShow on Windows. Logitech-camera tools
move it with *relative speed commands*, which this plugin now uses by default
(*Joystick and settings -> Pan/tilt method -> Auto*). Speed is set by pulsing those commands, so the stick
and the Speed slider still give you fine control. Zoom and focus use absolute positions.

## Manual focus
Hold **-** / **+** next to the Focus slider, drag the slider, or map "Focus -" / "Focus +" to joystick
buttons. Touching any of them switches autofocus off; press **AF** to turn it back on.

## Troubleshooting log
On every connect the plugin writes a capability table (every camera-control property, its range and
result code) plus the relative-movement probe result to the OBS log
(Help -> Log Files -> View Current Log, search for `ptz-pro2-control`).

## Notes
- Close Logi Tune / Camera Settings while using the dock; two apps fighting over the camera is the
  most common cause of "doesn't move".
- Speed is a fraction of the camera's full sweep per second. If the camera lags behind the stick
  or overshoots, lower the Speed slider.
- Windows only (DirectShow + WinMM).
