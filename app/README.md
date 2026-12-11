# XiaoCam phone app

The phone app for the XiaoCam camera (Seeed Studio XIAO ESP32-S3 Sense).
It talks to the camera over your local Wi-Fi, and uses Bluetooth only to
hand a new camera its Wi-Fi name and password.

Full documentation for the firmware and the app is in the [project README](../README.md).

## What the app does

- Shows the live picture from the camera (`/stream`)
- Shows battery level, recording state and SD card state (`/status`)
- Saves one picture to this phone (`/capture`)
- Saves 10 seconds of sound to this phone (`/audio`)
- Builds a 10-second MP4 video with sound on the phone and puts it in the gallery
- Starts and stops recording on the camera
- Finds a camera over Bluetooth and sends it the Wi-Fi name and password,
  then waits for the camera to report its address

## Where files are saved

- Pictures: `Pictures/XiaoCam`
- Sound: `Music/XiaoCam`
- Video with sound: `Movies/XiaoCam`

All three go through the Android media store, so no storage permission is
needed and the gallery sees the files.

## Build

You need Flutter 3.35 or newer and the Android SDK.

```bash
flutter pub get
flutter build apk --release
```

The APK lands in `build/app/outputs/flutter-apk/app-release.apk`.

To install it on a connected phone:

```bash
adb install -r build/app/outputs/flutter-apk/app-release.apk
```

## Limits

- No iPhone build was made or tested. The file-saving step is Android-only.
- There is no clip browser in the app; use the camera's web page for that.
- The video is made on the phone from the live stream, so a slow stream
  gives a choppy video. Nothing is recorded on the camera for this.
- Plain HTTP on the local network only; there is no HTTPS in the app.

See the [project README](../README.md) for the full list of what works and
what does not.
