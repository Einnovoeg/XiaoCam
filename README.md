# XiaoCam

![XiaoCam icon](assets/icon.png)

[![Add to Obtainium](assets/badge_obtainium.png)](https://apps.obtainium.imranr.dev/redirect?r=obtainium://app/%7B%22id%22%3A%22com.xiaocam.app%22%2C%22url%22%3A%22https%3A%2F%2Fgithub.com%2FEinnovoeg%2FXiaoCam%22%2C%22author%22%3A%22Einnovoeg%22%2C%22name%22%3A%22XiaoCam%22%2C%22preferredApkIndex%22%3A0%2C%22additionalSettings%22%3A%22%7B%5C%22apkFilterRegEx%5C%22%3A%5C%22xiaocam.%2A%5C%5C%5C%5C.apk%24%5C%22%2C%5C%22autoApkFilterByArch%5C%22%3Atrue%2C%5C%22ignoreVersionDetection%5C%22%3Afalse%2C%5C%22note%5C%22%3A%5C%22%5C%22%7D%22%7D)

XiaoCam turns a **Seeed Studio XIAO ESP32-S3 Sense** into a small network camera.
It streams live video, records JPEG frames to a microSD card, records only when
something moves, and gives you a web page that works on a phone and on a
computer.

The camera makes its own Wi-Fi access point on first boot, so you can set it up
from a phone with no cable and no app.

---

## What it does

**Live view and recording**

- MJPEG live stream in the browser (`/stream`)
- Records JPEG frames to a microSD card in numbered clip folders (`rec_000` … `rec_009`)
- Motion detection: records only while something moves, then keeps recording for 10 seconds.
  A check counts as motion only when the average change passes the threshold,
  at least 5% of pixels jump by 32 grey levels or more, and that holds for
  two checks in a row after a short quiet spell first, so a light change or
  sensor noise does not start a recording.
- Protects one clip from being overwritten
- Downloads a whole clip as a `.tar` file with one click
- Single JPEG still from `/capture` for apps, with or without an SD card
- **Audio only.** Records the PDM microphone to a 16 kHz mono WAV file, either
  to the device you are using or to the SD card. See the Audio page (`/sound`).
- **Saves straight to your phone or computer.** Stills, sound and whole clips
  download to the browser's Downloads folder. An SD card is optional for stills
  and sound.
- **Tools page.** Wi-Fi scan, Bluetooth scan, a PIN check, and a USB keyboard
  mode that types text into the computer the board is plugged into.
- **Hardware page.** Battery percentage, a button or touch pad on any free pin
  with a chosen action, and an I2C scan that names what it finds.
- **Detects the fitted camera at boot.** It reads the sensor ID and probes the
  driver for the largest frame size that really works, then offers only those
  sizes in the UI. Swap an OV2640 for an OV3660 or OV5640 and it adapts without
  a new build.

**Web interface**

- Works on a phone (390 px wide) and on a computer (1280 px and wider)
- Status pill: Live / Recording / Offline
- Shows recording state, motion state, frame count, SD card state, network mode, address and signal
- Tooltips on every button and control
- Clear loading, empty and error messages — no silent failures
- Same look on the camera page, the clips page and the setup page

**Camera settings** (kept in NVS, survive a reboot)

| Setting | Values |
|---|---|
| Resolution | QQVGA 160×120 up to 5MP 2592×1944, limited to what the fitted sensor supports |
| JPEG quality | 10 (best) to 63 (smallest) |
| Motion threshold | 5 (most sensitive) to 40 (least sensitive) |
| Frame interval | 10 ms to 5000 ms |
| Clip length | 30 s, 60 s, 2 min, 5 min |
| Motion detection | on / off |
| Bluetooth radio | on / off |
| Save stills to SD | on / off |

**Image tuning** (live, also saved)

Brightness, contrast, saturation, sharpness, denoise, exposure level, gain
ceiling, manual gain, manual exposure, special effect, white balance mode, and
the auto white balance / auto exposure / auto gain / pixel correction / gamma /
lens correction / downsize / mirror / flip / colour bar switches.

**Network**

- Starts its own access point `XiaoCam` so it is always reachable. Each camera makes its own random access-point password on first start (see Access point password below)
- Wi-Fi scan and join from the `/setup` page; the network is saved in NVS
- Answers at **http://xiaocam.local** on the local network (mDNS)
- Falls back to the access point when the saved network cannot be joined

**Security**

- Separate pages with a back button, so each job has its own screen
- Per-device login (HTTP Basic auth) stored in NVS, never in the source
- The device is open until you set a login on the `/setup` page
- Credentials are compared in constant time
- No certificate or private key is compiled into the firmware
- Path checks block `../` traversal on `/file` and `/download`
- Access point password is generated per camera on first start and saved in NVS. There is no shared default. See Access point password below.

**Camera detection**

At boot the firmware reads `sensor->id.PID` and probes `set_framesize()` from the
largest mode down. The first size the driver accepts is the real limit of the
fitted module. The result is printed on the serial console, for example:

```
[cap] sensor OV5640 (PID 0x5640) psram=yes, top mode 5MP 2592x1944 (index 13 of 0-13)
```

| Sensor | Largest mode |
|---|---|
| OV2640 | UXGA 1600×1200 |
| OV3660 | QXGA 2048×1536 |
| OV5640 | 5MP 2592×1944 |
| unknown | whatever the probe finds, VGA when it finds nothing |

If a stored resolution is too large for the camera that is fitted, the firmware
falls back to VGA and saves that, so an old setting cannot break the picture.
Without PSRAM the list is capped at SVGA, as in the CameraWebServer example.

**Bluetooth (BLE)**

A GATT service (UUID `0xA0A0`) with seven characteristics:

| UUID | Use |
|---|---|
| `0xA0A1` | motion state (notify) |
| `0xA0A2` | clip state (notify) |
| `0xA0A3` | capture trigger (write) |
| `0xA0A4` | device info (read) |
| `0xA0A5` | Wi-Fi network name (write) |
| `0xA0A6` | network state as JSON (read, notify) |
| `0xA0A7` | Wi-Fi password (write; this write starts the join) |

The camera advertises the service UUID and its name, so a phone app can filter
on either. Bluetooth runs on the NimBLE stack (about 65 KB of RAM) instead of
the Bluedroid stack the Arduino core uses by default (about 79 KB). The
remaining RAM is what makes the web pages arrive at all.

---

## Hardware

- Seeed Studio XIAO ESP32-S3 Sense (camera and PSRAM)
- microSD card, FAT32, 8–32 GB (optional but needed for recording)
- USB-C data cable

Wiring of the SD card on SPI (already set in `src/main.cpp`):

| Signal | GPIO |
|---|---|
| CS | 21 |
| MOSI | 9 |
| MISO | 8 |
| SCK | 7 |

---

## Install

### 1. Get the tools

Install [PlatformIO](https://platformio.org/) (the CLI, or the VS Code extension).

```bash
pip install platformio
```

The firmware needs one extra library, which `platformio.ini` already lists:
[NimBLE-Arduino](https://github.com/h2zero/NimBLE-Arduino) (Apache-2.0).
`pio run` downloads it on the first build. The phone app needs Flutter 3.35 or
newer and the Android SDK; `flutter pub get` installs the rest.

### 2. Build

```bash
git clone https://github.com/Einnovoeg/XiaoCam.git
cd XiaoCam
pio run
```

### 3. Flash

Connect the board with a USB-C data cable, then:

```bash
pio run -t upload
```

### 4. First start

1. The camera starts the access point **XiaoCam**. Its password is random and made for this camera only. Read it as described in Access point password below, then join that network.
2. Join that network from your phone or computer.
3. Open **http://192.168.4.1** or **http://xiaocam.local**.
4. Open **Setup**, pick your Wi-Fi network, enter the password, and press
   **Save and connect**. The camera restarts and joins your network.
5. On the same Setup page, set a **Device login**. After that, the camera asks
   for it.

### Access point password

Each camera creates its own random 16-character access-point password on its
first start and saves it in NVS. There is no fixed password in the firmware,
so the source code does not tell a stranger how to join your camera. The
password stays the same on every later boot unless the device storage is
erased.

Read it in any of these places:

- Serial log at 115200 baud: boot prints `AP up: SSID 'XiaoCam' password '...'`.
- Wi-Fi page (`/setup` or `/wifi`) under This camera: Access point password.
- `/status` JSON field `apPassword`, sent only while the access point is up.

If you forget it, erase the device storage (full reflash) and the camera
makes a new one on the next start. Bluetooth setup does not need this
password.

To find the camera later, use `http://xiaocam.local` or look at the serial
console (115200 baud) — the IP address is printed at boot.

---

## Web pages

The interface is a small set of pages, not one long scroll. Every page has a
back arrow to the home screen and the same footer links.

| Page | What it is for |
|---|---|
| `/` | Home: state, network, and tiles that lead to each page |
| `/live` | Live view, record, protect, motion, snapshot, clip download |
| `/camera` | Resolution, quality, motion threshold, frame interval, clip length, on/off switches |
| `/tuning` | Brightness, contrast, saturation, sharpness, denoise, exposure, gain, effects, white balance, mirror and flip |
| `/still` | Save one still picture to this device, with or without the SD card |
| `/sound` | Record sound only: 5, 10, 15 or 30 seconds, to this device or also to the SD card |
| `/tools` | Wi-Fi scan, Bluetooth scan, PIN check, and typing on a computer over USB |
| `/hardware` | Battery percentage, buttons and touch pads, I2C scan |
| `/wifi` | Join a network, device login, HTTPS certificate |
| `/bluetooth` | BLE radio, service table, test trigger |
| `/clips` | Clips on the SD card: free space, frames, download |
| `/setup` | Alias of `/wifi`, kept for old links |

## HTTP API

| Route | Method | Use |
|---|---|---|
| `/status` | GET | JSON: recording, motion, frames, clip, SD, network |
| `/control?action=toggle` | GET | Start or stop recording |
| `/control?action=protect` | GET | Protect the current clip |
| `/control?action=motion_toggle` | GET | Motion detection on or off |
| `/control?action=motion_threshold&value=N` | GET | Set the motion threshold (1–80) |
| `/control?var=NAME&val=N` | GET | Set one image control (see `/sensor`) |
| `/sensor` | GET | JSON: every setting, the sensor model, and the resolutions it supports |
| `/settings?...` | GET/POST | Save camera settings (see below) |
| `/capture?save=0\|1` | GET | One JPEG frame |
| `/stream` | GET | MJPEG stream |
| `/clips` | GET | Clip browser |
| `/file?path=/rec_000/frame_000001.jpg` | GET | One frame |
| `/download?clip=current` | GET | Clip as a `.tar` file |
| `/scan` | GET | Wi-Fi scan results |
| `/connect?ssid=…&pass=…` | GET | Save Wi-Fi and restart |
| `/formatcard` | POST | Erase the card and make a fresh FAT32 filesystem |
| `/forget` | GET | Delete the saved Wi-Fi name and password, then restart as the `XiaoCam` access point |
| `/setauth?user=…&pass=…` | POST | Save or clear the device login |
| `/setcert` | POST | Save a PEM certificate and key, then restart for HTTPS |
| `/audio?seconds=N&save=0\|1` | GET | Record the microphone (1–30 s) and return a WAV file |
| `/blescan?seconds=N` | GET | JSON list of nearby Bluetooth devices (2–10 s) |
| `/hid?enter=0\|1` | POST | Type the request body into the computer over USB |
| `/power` | GET/POST | Battery voltage and percentage; set the divider pin and ratio |
| `/inputs?detect=MS` | GET | Free pins, their state, and what each one is mapped to |
| `/inputmap?pin=N&action=…` | POST | Set what a pin does: `none`, `photo`, `video`, `audio` |
| `/i2c?sda=N&scl=N` | GET | Scan the I2C bus and name common devices |
| `/control?action=newclip` | GET | Start a new clip (same as the BLE trigger) |
| `/setup` | GET | Setup page |
| `/generate_204`, `/hotspot-detect.html`, `/connecttest.txt`, `/ncsi.txt` and the other probe paths | GET | Answer the phone's "is there internet?" check with a redirect to the camera page, so Android and iOS keep the access point |

`/settings` accepts: `resolutionIndex`, `qualityIndex`, `motionThreshIndex`
(zero-based, 0–8), `frameIntervalMs` (10–5000), `clipSeconds` (10–3600),
`motionEnabled`, `bleEnabled`, `snapshotSave` (0/1).

All routes except `/setup`, `/scan`, `/connect`, `/setauth` and `/` need the
login once one is set. `/` needs it too.

---

## What works, and what does not

This is an honest list. Please read it before you open an issue.

**Tested and working**

- Build and flash with PlatformIO
- Wi-Fi access point, Wi-Fi scan, joining a network, reboot after save
- Live stream, `/status`, `/sensor`, `/capture`
- Camera settings and image tuning applied to the sensor
- Web pages at 390 px and 1280 px wide, on a phone-sized and a desktop-sized window
- Error and empty states (for example: no SD card)
- Every web page opens over the camera's own access point: `/`, `/camera`,
  `/wifi`, `/live`, `/sound`, `/tools`, `/hardware`, `/clips`, `/bluetooth`,
  `/tuning`, `/still` and `/setup` returned 10–17 KB each in under a second
- The live stream and one still picture over the access point (`/stream` sent
  359 KB in 6 s, `/capture` returned a valid JPEG)
- An Android phone joined `XiaoCam`, got an address and fetched `/status`; the
  network probe answers with a redirect, so the phone offers "Sign in to
  network" instead of dropping the access point
- The "Sign in to network" window on an Android phone. The access point now
  runs a small name service: every name answers `192.168.4.1`, so the phone's
  own internet check reaches the camera and it offers "Sign in to a Wi-Fi
  network XiaoCam". Checked on the phone: `captive.apple.com` and
  `connectivitycheck.gstatic.com` resolved to `192.168.4.1`, the camera log
  showed `[captive] /generate_204`, and the notification appeared in the shade.
- The Bluetooth handover after the move to NimBLE. A Bluetooth client on a
  laptop found `XiaoCam`, connected, saw the service `0xA0A0` with all seven
  characteristics, and wrote a network name to `0xA0A5` and a password to
  `0xA0A7`. The camera started joining, published
  `{"connected":true,"ip":"192.168.x.x",...}` on `0xA0A6` and answered on that
  address. A second pair of writes sent during the first join took over
  cleanly, with no left-over error message.
- Forgetting a network and joining it again. `/forget` cleared the saved name
  and password, the camera restarted with `No saved credentials — starting
  setup AP.`, and `/connect` with the right password brought it back to
  192.168.x.x (serial log: `Saved Wi-Fi credentials for 'YourNetworkName'`,
  `[wifi] trying 'YourNetworkName' as WPA3-SAE, protected frames required`,
  `-> joined at 192.168.x.x`). The Wi-Fi page shows the new "Forget this
  network" button on a phone.
- The Bluetooth scan on the Tools page, checked on an Android phone: the
  "Scan Bluetooth" button filled the list with nearby devices after about six
  seconds, each with its address and signal strength, and the scan also worked
  when the phone was on the camera's own access point.
- **Recording, the clips page and the tar download, with a real card in the
  slot.** The 64 GB card shipped as exFAT, so the camera saw no usable volume
  (`f_mount failed: (13) There is no valid FAT volume`); the new "Format the
  card" button on the Clips page erased it and wrote FAT32, and the status
  then showed `"sdAvailable":true` at 60350 MB. Recording with motion off,
  rotation to `rec_001`..`rec_009` at 10-20 s per clip, the `/clips` page, and
  single-frame download (`/file`, 6728 bytes, valid JPEG) all worked.
- **The tar download, rewritten.** It streamed with chunked sending, which
  truncated at 11024 of 15616 bytes and hung the server. It now builds the
  whole archive in PSRAM first (any clip up to 8 MB) and sends it in one call
  with a content length. A finished clip downloaded 145920 bytes with 19
  members, each a real JPEG; the current clip also downloads.

**Known problems and gaps**

- **Settings after a reboot were reset in an earlier build.** The cause was
  fixed: two NVS key names were longer than the 15-character NVS limit, so the
  motion threshold and the snapshot switch never saved. The fix is in the
  current source, but it has **not been re-tested on hardware after a reboot**.
- **Recording and clip download were tested on hardware with a card in the
  slot.** Note that a fresh card of 64 GB or more is exFAT, so the camera
  reports no card until it is formatted: now there is a "Format the card"
  button on the Clips page, with a confirm prompt because it erases the card.
  Formatting gave a 59 GB FAT32 card that mounted cleanly.
- **The recording path had a bug where every frame save looked like a failure.**
  A closed file reads as false, so the code that ran after `close()` always took
  the error path: the frame counter never moved, every frame overwrote
  `frame_000000.jpg`, and the log filled with "Failed to save frame to SD".
  Fixed and re-tested: frames count up and land in distinct files.
- **The tar download used chunked sending and truncated.** `curl` got 11024 of
  15616 bytes, tar read only two files, and the camera stopped answering until
  the next request. The archive is now built in PSRAM (capped at 8 MB) and sent
  in one call with a length, and it completes: a finished clip (`rec_000`)
  downloaded at 145920 bytes with 19 valid members, each a real JPEG. The
  same one-send form is now used for single frames on the clips page, whose
  links also failed before because the page built paths without the leading
  slash the handlers demanded. A frame of 6728 bytes opened fine in both path
  forms, and `..` traversal is still refused (HTTP 400).
- Clip rotation is real: at 10 s per clip rows `rec_000`..`rec_004` appeared in
  order, and the status counter (`frames`) kept growing (9 then 17 over 8 s).
  Motion-triggered recording was tested on hardware with motion on: movement
  did start recording, but so did an idle, empty desk. The "hold" time
  (`motionUntil`) kept moving, so `rec_001` accumulated 748 frames with
  nothing in the room. The cause: the first frame after each switch to the
  small grey picture is stale, the settle wait was only 10 ms, and the old
  baseline blend updated only every second byte, so half of it never changed.
  That is fixed in this source: throw away the first frame after each switch,
  wait 40 ms, count pixels that jumped by 32 grey levels or more, need two
  qualifying checks in a row, and take the whole frame as the new baseline.
  That first fix (commit `71d9b5a`) was then flashed and tried on hardware:
  at an idle, empty desk it **still fired repeatedly** (`motionUntil` kept
  refreshing, frames kept climbing) even with the threshold set to 40, so
  that fix alone was not enough. The current source raises the share gate
  from 2% to 5% and adds a quiet-start rule (12 quiet checks, about 3 seconds,
  must pass before a motion window may open; the window then stays open while
  motion continues), plus a `[motion]` serial debug line. With motion on at
  the idle desk the frame count then stayed frozen and `motionUntil` stayed
  at 0. A real hand wave **has not been verified on hardware** yet: nobody was
  at the bench to wave, so please test it and report back. Motion *detection*
  on/off via `/control?action=motion_toggle` also did not survive a reboot in
  testing (the toggle was lost); a persistence fix is in the working tree and
  is **pending a final hardware re-test**, so do not rely on it across a reboot
  yet — please confirm whether your build keeps the setting.
- **The Flutter app itself was not run on a phone after the move to NimBLE.**
  The handover was checked with a Bluetooth script that makes the same calls
  the app makes (same service, same writes, same order). The app now also asks
  for a 185-byte packet before it looks for the service, so a long Wi-Fi
  password fits in one write, but that change has not been tried on a phone.
- **A Wi-Fi join takes about 11 seconds when it works, and about a minute when
  it fails.** At boot the camera scans for every radio that carries the saved
  network name (about 8 seconds), works out which security settings each radio
  accepts, and tries the best setting of each radio first, with 8 seconds for
  each try. The best pair gets a second try when the first try got no clear
  refusal (reasons 0, 4 or 8). A failed sweep ends in access point mode. The
  app shows "joining" during this time. The camera also remembers every
  security setting that has joined before and tries those first.
- **One 2.4 GHz radio can refuse the camera while another radio with the same
  name accepts it.** On the test network two boxes publish the same name: a
  main router on channel 2 (WPA2/WPA3 mixed, strongest at about -42 dBm) and an
  extender on channel 11 (plain WPA2, about -60 dBm). The main router answered
  every setting with reason 2 (auth expire) or reason 4 (association expire);
  the extender joined in 1-2 seconds. The old code always picked the strongest
  radio, so all 15 cold boots on 2026-12-14 failed. Since 2026-12-15 the camera
  scans for all radios with the name, puts plain WPA2/WPA3 before WPA2/WPA3
  mixed, tries the best setting of each radio first, and moves its setup access
  point to the target radio's channel before each pinned try. Measured on
  2026-12-15 with this logic: 22 cold boots, 13 joined, 9 failed. Every join
  went through the channel-11 extender, in about 11 seconds from power-on (one
  took 17 s); no boot ever joined the channel-2 router. The extender joined
  5 of 5 boots in the first run and 3 of 3 in another run, then later runs
  failed more often: reason 0 (no answer), reason 4, reason 201 (network not
  found), or the camera associated to the extender but got no address within
  8 to 25 seconds. So the remaining failures come from the extender and its
  link, not from the attempt order. A public report says ESP32-S3 auth frames
  can be dropped by OpenWrt and Ubiquiti routers unless 2.4 GHz legacy 11b
  rates are allowed, the channel width is 20 MHz, and the network is WPA2-PSK
  only (nodestark/mdb-esp32-cashless issue 64). A camera-side try to turn off
  11b rates was rejected by the driver after Wi-Fi start, so the fix for the
  main router is on the router: for OpenWrt 2.4 GHz set `htmode='HT20'`,
  `legacy_rates='1'`, `encryption='psk2+ccmp'` and `ieee80211w='0'`, then
  reload Wi-Fi. A wrong password still fails every try. This known issue is
  NOT closed: the camera is reliable only when a compatible radio answers
  both the join and DHCP. If every boot fails, power-cycle the router or
  extender, restart the camera, or send the details again from the app.
  "Forget this network" also deletes the remembered settings.
- **Most entries in the Bluetooth list show `(no name)`.** Many devices, and
  phones in particular, send only a changing address and no name, so the list
  shows the address and the signal strength. A few devices give a name
  (`KeyLinkerBLE-...`, for example).
- **Access points that need a hidden network or a strange security mode may
  still fail.** The camera only tries WPA3 and WPA2 (and open networks) and
  reports the driver's reason code when all of them fail.
- **A device login password of 64 characters or more locks you out.** The value
  is saved in full but compared against only the first 63 characters, so the
  login never matches. Use a shorter password until this is fixed.
- **HTTPS does not start by default.** Port 443 needs a certificate and key in
  NVS. Paste them on the Wi-Fi page (each 3000 bytes or less); the camera
  restarts and starts HTTPS. This path has not been tested on hardware yet, so
  use HTTP on your own network only until you check it.
- **HTTP Basic auth over plain HTTP is not encrypted.** On an open network
  anyone who can watch the traffic can read the login. Add a certificate, or
  use the camera only on a network you trust.
- The access point password is unique per camera. There is no fixed default in the source. See Access point password below.
- **The microphone was not tested on hardware.** The PDM driver (GPIO41 data,
  GPIO42 clock) builds and the page works against a mock, but no recording has
  been made on a real board yet.
- **The USB keyboard was not tried on a computer.** The board needs a USB data
  cable (not a charge-only cable), and the text uses a US keyboard layout.
- **The Bluetooth scan was not tried against real devices.** It compiles and the
  page works against a mock. A scan pauses nothing else, but long scans will
  hide the camera from a phone for their length.
- **The PIN check is advice, not a test.** It rates what you type and lists
  common PINs. It does not try PINs on any lock or network.
- **Battery percentage needs two resistors.** The XIAO ESP32-S3 and the Sense
  have no battery-sense pin. Seeed says so. Wire BAT+ to D0, D0 to GND, two
  equal resistors (200 kΩ is a good size), and the page reads about half the
  cell voltage. Without them the page shows "No monitor".
- **Button detection is a change, not an identity.** The board can only see
  that a pin moved, not what is soldered to it. Press the button during the
  4 second window, then pick the action.
- No OTA update, no time stamp on frames.
- Sound and video are separate files; there is no film with sound.
- One camera per device; no multi-camera view.

**Help wanted**

If you can test a case above, or you can fix one, please do. Open an issue with
what you tried, what happened, and your board and firmware version. Pull
requests are welcome. Bug reports from real hardware are the most useful thing
you can send.

---

## Project layout

```
src/main.cpp        the whole firmware: camera, SD, HTTP, BLE, settings, web pages
platformio.ini      build settings for the XIAO ESP32-S3
assets/icon.png     project icon
assets/badge_obtainium.png  "Add to Obtainium" badge (from the Obtainium project, see NOTICE.md)
LICENSE             MIT licence for this project
NOTICE.md           credits and third-party licences
```

---

## Dependencies

**Firmware** (installed by PlatformIO on the first build):

- PlatformIO (`pip install platformio`, or the VS Code extension)
- `espressif32` platform and the Arduino-ESP32 core (version range comes with the platform)
- [NimBLE-Arduino](https://github.com/h2zero/NimBLE-Arduino) `h2zero/NimBLE-Arduino@^2.3.0` (Apache-2.0), listed in `platformio.ini` `lib_deps`

**Phone app** (installed by `flutter pub get`, versions in `app/pubspec.yaml`):

- Flutter 3.35 or newer with Dart SDK `^3.9.0`, and the Android SDK
- `flutter_blue_plus` ^1.35.5 — Bluetooth setup
- `http` ^1.2.2 — camera HTTP calls
- `permission_handler` ^11.4.0 — Bluetooth and location permissions
- `shared_preferences` ^2.3.3 — saved camera address and login
- `url_launcher` ^6.3.1 — links in the About section
- `cupertino_icons` ^1.0.8 — icons

---

## Release 1.0.0

First public release.

**Firmware:**

- NimBLE Bluetooth stack, with the Wi-Fi handover over service `0xA0A0`
- Captive-portal name service on the access point, so a phone offers "Sign in to network" instead of dropping the access point
- Wi-Fi join that remembers every security setting that worked before, plus a "Forget this network" action
- "Format the card" button on the Clips page (a fresh 64 GB card is exFAT; the camera formats it to FAT32)
- Frame-save fix (a closed file read as a failure, so every frame overwrote the first file)
- Clip download (`.tar`) built whole in PSRAM and sent in one call, so it no longer truncates
- Clips page with working frame and clip links
- Motion-detection fix: throw away the stale first frame after each switch to the small grey picture, wait 40 ms instead of 10 ms, and count motion only when at least 5% of pixels jump by 32 grey levels or more on two checks in a row, after a short quiet spell first (a "quiet-start" rule: 12 quiet checks must pass before a recording window may open, and the window then stays open while motion continues). On hardware the first version of this fix (2% gate, commit `71d9b5a`) still recorded at an idle, empty desk even at threshold 40; with the raised gate and quiet-start rule the idle desk stayed quiet (frame count frozen, `motionUntil` at 0). A real hand wave has **not been verified on hardware** yet, and the motion on/off toggle's persistence across a reboot is fixed in the working tree but **pending final hardware re-test**.

**Phone app:**

- Live stream, battery/recording/SD state
- Save a picture, 10 seconds of sound, or a 10-second MP4 video with sound
- Bluetooth Wi-Fi handover (writes the network name, then the password, then watches the status)
- About section with Support and project links
- Install and update tracking through Obtainium (see below)

---

## Support

If XiaoCam is useful to you, you can buy me a coffee:
https://buymeacoffee.com/einnovoeg

## Credits

XiaoCam builds on the **Xiao-ESP32-S3-Spy-Cam** project by **Valley Tech**
(`git.churchofmalware.org/Valleytech/Xiao-ESP32-S3-Spy-Cam`). Thank you for the
original camera, recording and clip-download design.

This firmware uses the Arduino-ESP32 core, ESP-IDF, esp32-camera, mbedTLS,
FreeRTOS, and the ESP HTTP server. See [NOTICE.md](NOTICE.md) for the licences.

## Licence

MIT. See [LICENSE](LICENSE).

---

## Phone app (Flutter)

The `app/` folder is a Flutter app. One code base, so the same app runs on
Android and on iPhone. It is a debug build for now; there is no store listing.

**What it does**

- Shows the live picture (MJPEG from `/stream`)
- Shows battery percentage, recording state and SD card state
- Saves a still to the phone (`/capture`)
- Saves 10 seconds of sound to the phone (`/audio`)
- Builds a real MP4 video with sound from the live stream and puts it in the gallery
- Starts and stops recording
- Finds the camera over Bluetooth, sends the Wi-Fi name and password, and
  waits for the address (service `0xA0A0`, characteristics `0xA0A5`, `0xA0A6`,
  `0xA0A7`)

**Build it**

```
cd app
flutter pub get
flutter build apk --debug
adb install -r build/app/outputs/flutter-apk/app-debug.apk
```

Targets Android 16 (API 36) and newer, built against API 37. The minimum is
Android 8 (API 26). For iPhone, open `app/` in Xcode from a Mac with Flutter
installed.

**Install the Android app with Obtainium**

[Obtainium](https://github.com/ImranR98/Obtainium) tracks this repository's
releases and installs updates for you. Install Obtainium on the phone, then
tap the "Add to Obtainium" badge at the top of this README: it opens
Obtainium with this app ready to add. Each release carries an APK asset whose
name starts with `xiaocam` and ends with `.apk`, and that is the file
Obtainium picks.

**Where files go**

Android: Pictures/XiaoCam for stills, Music/XiaoCam for sound, and
Movies/XiaoCam for video. All three go through MediaStore, so no storage
permission is needed and the gallery sees them. iPhone support for saving is
not written yet.

### App limits (not done yet)

- **No iPhone build was made or tested.** The Dart code is shared, but the
  file-saving step is Android-only, and nothing has been run on iOS.
- **Bluetooth setup was never tried on a real phone with a real camera.** The
  screens work and the code runs, but the pairing and handover path is unproven.
- **The video is made on the phone.** The app records about ten seconds of
  the live stream, encodes the pictures as H.264 and the sound as AAC, and joins
  them into one MP4. The picture rate follows the stream, so a slow stream gives
  a choppy video. Nothing is recorded on the camera for this.
- **Picture and sound start at slightly different moments.** They are fetched as
  two separate downloads, so they can be up to about a second apart.
- **No clip browser in the app.** It records a new short video; it cannot
  list or play what the camera has on its SD card.
- **No HTTPS in the app.** It speaks plain HTTP on the local network.
- **No image tuning in the app.** Use the camera's web page for that.
