# Credits and third-party licences

XiaoCam is a derivative work. This file records where the code came from and
which licences apply.

## Original project

**Xiao-ESP32-S3-Spy-Cam** by **Valley Tech**
<https://git.churchofmalware.org/Valleytech/Xiao-ESP32-S3-Spy-Cam>

The original project supplied the idea of a XIAO ESP32-S3 Sense security camera
with an MJPEG stream, SD card clip folders, motion-triggered recording and
one-click clip download. The recording layout, the clip rotation scheme and the
TAR download format in this firmware follow that work.

The upstream repository did not include a licence file at the time of writing.
The MIT licence in this repository covers the changes made here. If you reuse
this code, please credit Valley Tech as the original author, and respect any
licence the upstream project publishes later.

## Components used at build time

These are pulled in by PlatformIO and the Arduino-ESP32 core. They are not
copied into this repository.

| Component | Licence | Link |
|---|---|---|
| Arduino-ESP32 core | LGPL-2.1 | https://github.com/espressif/arduino-esp32 |
| ESP-IDF | Apache-2.0 | https://github.com/espressif/esp-idf |
| esp32-camera | Apache-2.0 | https://github.com/espressif/esp32-camera |
| mbedTLS | Apache-2.0 | https://github.com/Mbed-TLS/mbedtls |
| FreeRTOS (as shipped in ESP-IDF) | MIT | https://github.com/FreeRTOS/FreeRTOS-Kernel |
| NimBLE-Arduino (h2zero) | Apache-2.0 | https://github.com/h2zero/NimBLE-Arduino |
| ESP-NimBLE host (inside NimBLE-Arduino) | Apache-2.0 | https://github.com/espressif/esp-nimble |

Each component keeps its own copyright and licence. Nothing here changes those
terms. If you redistribute a firmware binary, include the licence texts of the
components above, as their licences require.

## Fonts and images

- The web pages use system fonts only. No font files are shipped.
- `assets/icon.png` was generated for this project and is released under the
  same MIT licence as the code.
- `assets/badge_obtainium.png` (the "Add to Obtainium" badge linked at the
  top of the README) comes from the **Obtainium** project by ImranR98
  (<https://github.com/ImranR98/Obtainium>). It is that project's official
  badging asset, hosted here as their wiki asks projects to do. Credit and
  thanks to ImranR98 and the Obtainium contributors; the badge is theirs,
  not part of the MIT licence above.
