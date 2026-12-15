// =========================================================================
// XiaoCam -- firmware for the Seeed Studio XIAO ESP32-S3 Sense
// =========================================================================
//
// What this is: a small network camera in one file. It streams live video
// (MJPEG), records JPEG frames to a microSD card in rotating clip folders
// (rec_000 .. rec_009), records on movement when that is switched on,
// serves a phone-friendly web UI, and advertises a Bluetooth Low Energy
// (BLE) service so the phone app can hand it Wi-Fi details. It starts its
// own access point if it cannot join a saved network, so it is always
// reachable for setup.
//
// Hardware: Seeed XIAO ESP32-S3 Sense (camera OV2640/OV3660/OV5640,
// PSRAM, PDM microphone on GPIO41/42, SPI SD card on CS21/MOSI9/MISO8/SCK7).
// See README.md for wiring, install steps and the honest list of what
// does not work yet.
//
// Licence: MIT (see LICENSE). This work builds on Valley Tech's
// Xiao-ESP32-S3-Spy-Cam project -- full credit to Valley Tech as the
// original author; see NOTICE.md for third-party licences. No network
// name, password, certificate or private key is baked into this file:
// everything personal is entered at setup time and kept in NVS.
// =========================================================================

#include <Arduino.h>
#include "esp_camera.h"
#include <WiFi.h>
#include "esp_wifi.h"
#include <Preferences.h>
#include <mbedtls/base64.h>
#include "esp_random.h"  // esp_fill_random: per-camera AP password generation
#include <lwip/udp.h>       // the name service below uses the network stack directly
#include <lwip/tcpip.h>     // LOCK_TCPIP_CORE: its calls must hold the stack lock
#include <ESPmDNS.h>
// Bluetooth: NimBLE instead of the Bluedroid stack that the Arduino core uses
// by default. Bluedroid took about 79 KB of internal RAM, which left the web
// server with roughly 5 KB and made every page arrive empty (a white page on a
// phone). NimBLE needs about a third of that, and the rest goes to the pages,
// the Wi-Fi join and the camera stream. The BLE* names below still work because
// NimBLE-Arduino provides them as aliases.
#include <NimBLEDevice.h>
#include "esp_http_server.h"
#include "esp_https_server.h"
#include <SPI.h>
#include <SD.h>
#include <Wire.h>      // I2C scanner on the Hardware page
#include "freertos/FreeRTOS.h"
// PDM microphone (ESP-IDF I2S driver). The Sense board has a digital mic on
// GPIO41 (data) and GPIO42 (clock).
#include <driver/i2s_pdm.h>
#include <driver/i2s_common.h>
// Native USB keyboard for the Tools page. Built only when the USB port is a
// real USB device (see build_flags in platformio.ini).
#ifdef ARDUINO_USB_MODE
#if ARDUINO_USB_MODE
#define XIAO_HAS_USB_HID 1
#include <USB.h>
#include <USBHIDKeyboard.h>
static USBHIDKeyboard UsbKeyboard;
#endif
#endif
// NVS preference keys for per-device credentials
#define NVS_AUTH_USERNAME "auth_username"
#define NVS_AUTH_PASSWORD "auth_password"
#define NVS_SERVER_CERT "server_cert_pem"
#define NVS_SERVER_KEY "server_key_pem"

// Helper: read auth credentials from NVS.
//
// isKey() is checked first on purpose. getString() on a key that is not there
// logs an error through printf, and printf needs about 700 bytes of stack.
// This runs inside the web server task, which has 4 KB in total, so calling it
// on a fresh device (no login yet) pushed the task past its stack and reset the
// board. That made "Save and connect" on the Wi-Fi page restart the camera
// without saving anything, so the camera never joined the new network.
static bool loadAuthFromNVS(const char** out_user, const char** out_pass) {
  static char stored_user[64];
  static char stored_pass[64];
  Preferences prefs;
  if (!prefs.begin("xicamcfg", true)) return false;   // read only
  if (!prefs.isKey(NVS_AUTH_USERNAME) || !prefs.isKey(NVS_AUTH_PASSWORD)) {
    prefs.end();
    return false;   // no login stored: the device is open
  }
  String user_str = prefs.getString(NVS_AUTH_USERNAME, "");
  String pass_str = prefs.getString(NVS_AUTH_PASSWORD, "");
  prefs.end();
  strncpy(stored_user, user_str.c_str(), sizeof(stored_user) - 1);
  stored_user[sizeof(stored_user) - 1] = '\0';
  strncpy(stored_pass, pass_str.c_str(), sizeof(stored_pass) - 1);
  stored_pass[sizeof(stored_pass) - 1] = '\0';
  if (!stored_user[0] || !stored_pass[0]) return false;
  *out_user = stored_user;
  *out_pass = stored_pass;
  return true;
}

// Constant-time string compare. Used for credentials so the time taken does
// not reveal how many leading characters of a guess were correct.
static bool constantTimeEquals(const char* a, const char* b) {
  size_t la = strlen(a);
  size_t lb = strlen(b);
  if (la != lb) return false;
  uint8_t diff = 0;
  for (size_t i = 0; i < la; i++) diff |= (uint8_t)(a[i] ^ b[i]);
  return diff == 0;
}

// Send a 401 with a Basic challenge so the browser asks the user to log in.
static esp_err_t rejectUnauthorized(httpd_req_t *req) {
  httpd_resp_set_status(req, "401 Unauthorized");
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"XiaoCam\", charset=\"UTF-8\"");
  httpd_resp_send(req, "Authentication required\n", HTTPD_RESP_USE_STRLEN);
  return ESP_FAIL;
}

// Verify the HTTP Basic credentials against the values stored in NVS.
// Returns ESP_OK when the request may proceed.
//
// When no credentials are stored yet (first boot, before /setauth) the device
// is open, so the owner can configure it. As soon as a username and password
// are saved, every protected page and API call needs them.
static esp_err_t nvs_check_auth(httpd_req_t *req) {
  const char* user = NULL;
  const char* pass = NULL;
  if (!loadAuthFromNVS(&user, &pass)) {
    return ESP_OK;  // not configured yet
  }

  char auth[192];
  if (httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) != ESP_OK) {
    return rejectUnauthorized(req);
  }
  if (strncmp(auth, "Basic ", 6) != 0) {
    return rejectUnauthorized(req);
  }

  // Decode "Basic base64(user:password)" and compare with the stored pair.
  unsigned char decoded[192];
  size_t dlen = 0;
  int rc = mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &dlen,
                                 (const unsigned char*)auth + 6, strlen(auth + 6));
  if (rc != 0) {
    return rejectUnauthorized(req);
  }
  decoded[dlen] = '\0';

  char expected[192];
  snprintf(expected, sizeof(expected), "%s:%s", user, pass);
  if (!constantTimeEquals((const char*)decoded, expected)) {
    return rejectUnauthorized(req);
  }
  return ESP_OK;
}


// Helper: write auth credentials to NVS
static void saveAuthToNVS(const char* user, const char* pass) {
  Preferences prefs;
  prefs.begin("xicamcfg", false);
  prefs.putString(NVS_AUTH_USERNAME, user ? user : "");
  prefs.putString(NVS_AUTH_PASSWORD, pass ? pass : "");
  prefs.end();
}

// Helper: read server cert/key from NVS
static bool loadTLSFromNVS(const char** out_cert, size_t* out_cert_len, const char** out_key, size_t* out_key_len) {
  static char stored_cert[8192];
  static char stored_key[8192];
  Preferences prefs;
  if (!prefs.begin("xicamcfg", false)) return false;
  String cert_str = prefs.getString(NVS_SERVER_CERT);
  String key_str = prefs.getString(NVS_SERVER_KEY);
  prefs.end();
  strncpy(stored_cert, cert_str.c_str(), sizeof(stored_cert) - 1);
  stored_cert[sizeof(stored_cert) - 1] = '\0';
  strncpy(stored_key, key_str.c_str(), sizeof(stored_key) - 1);
  stored_key[sizeof(stored_key) - 1] = '\0';
  if (!stored_cert[0] && !stored_key[0]) return false;
  if (stored_cert[0]) { *out_cert = stored_cert; *out_cert_len = strlen(stored_cert); }
  else { *out_cert = NULL; *out_cert_len = 0; }
  if (stored_key[0]) { *out_key = stored_key; *out_key_len = strlen(stored_key); }
  else { *out_key = NULL; *out_key_len = 0; }
  return (*out_cert != NULL || *out_key != NULL);
}

// NVS stores a string in one entry, and that entry has a hard limit just under
// 4000 bytes. A truncated certificate is worse than none, so refuse anything
// larger instead of writing half a PEM file.
static const size_t NVS_TLS_MAX = 3000;

// Helper: write server cert/key to NVS. Returns false when the input is empty
// or too large to keep whole.
static bool saveTLSToNVS(const char* cert, size_t cert_len, const char* key, size_t key_len) {
  if (!cert || !key || cert_len == 0 || key_len == 0) return false;
  if (cert_len > NVS_TLS_MAX || key_len > NVS_TLS_MAX) return false;

  Preferences prefs;
  if (!prefs.begin("xicamcfg", false)) return false;
  prefs.putString(NVS_SERVER_CERT, cert);
  prefs.putString(NVS_SERVER_KEY, key);
  prefs.end();
  return true;
}

#include "freertos/semphr.h"

// =========================
// USER SETTINGS
// =========================
// =========================
// WiFi credentials (stored in NVS, set via the /setup page)
// =========================
// No network is baked into the firmware: the device starts its own access
// point and the owner picks a network on the /setup page.
static const char* DEFAULT_SSID = "";
static const char* DEFAULT_PASS = "";

static String g_ssid = DEFAULT_SSID;
static String g_pass = DEFAULT_PASS;

// Fallback access point — started automatically if the station connection
// fails, so the camera is always reachable (connect a phone to this SSID).
//
// The SSID is the same on every camera. The password is NOT: each camera
// makes its own random password on its first start and keeps it in NVS
// (g_apPass below, function loadOrCreateApPassword()). There is no fixed
// default in the source, so a stranger who reads this code cannot join
// someone else's camera network. The owner can read the password in three
// places: the serial log at (115200 baud) boot, the Wi-Fi/setup web page
// while joined to the access point, and the /status JSON field "apPassword"
// (only sent while the access point is up). The password is generated with
// the ESP32 hardware random source, so it differs on every device.
const char* AP_SSID = "XiaoCam";
static char g_apPass[17] = "";        // 16 random chars + NUL; empty until loaded
static bool g_apMode = false;

// Return this camera's access-point password, creating and saving a random
// one on first start. Called once before the access point starts, so every
// later boot reuses the same password and the phone never has to relearn it.
// The alphabet avoids easily-confused characters (0/O, 1/l) so the password
// can be typed from the serial log without mistakes.
static const char* loadOrCreateApPassword() {
  if (g_apPass[0]) return g_apPass;
  Preferences prefs;
  if (prefs.begin("xicamcfg", true) && prefs.isKey("apPass")) {
    String saved = prefs.getString("apPass", "");
    prefs.end();
    if (saved.length() >= 8 && saved.length() < (int)sizeof(g_apPass)) {
      strncpy(g_apPass, saved.c_str(), sizeof(g_apPass) - 1);
      g_apPass[sizeof(g_apPass) - 1] = '\0';
      return g_apPass;
    }
  }
  static const char kAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnpqrstuvwxyz23456789";
  uint8_t rnd[16];
  esp_fill_random(rnd, sizeof(rnd));
  for (size_t i = 0; i < sizeof(rnd); i++) {
    g_apPass[i] = kAlphabet[rnd[i] % (sizeof(kAlphabet) - 1)];
  }
  g_apPass[sizeof(rnd)] = '\0';
  if (prefs.begin("xicamcfg", false)) {
    prefs.putString("apPass", g_apPass);
    prefs.end();
  }
  Serial.printf("[ap] new random access-point password created and saved (%u chars)\n",
                (unsigned)strlen(g_apPass));
  return g_apPass;
}

// BLE characteristic pointers (set in setup, used in loop)
static BLECharacteristic* pMotionChar = nullptr;
static BLECharacteristic* pClipChar = nullptr;
static BLECharacteristic* pTriggerChar = nullptr;
static BLECharacteristic* pInfoChar = nullptr;
// Wi-Fi handover for the phone app: the app writes the network name and the
// password over Bluetooth, then reads the IP from the status characteristic.
static BLECharacteristic* pNetChar      = nullptr;
static String g_bleSsid;   // held between the two writes, then cleared

// Application settings (persisted in NVS)

static bool g_motionEnabled = true;
static uint8_t g_resolutionIndex = 3;   // VGA (640x480) index in the list above
static uint8_t g_qualityIndex = 3;     // Quality 15 (index 3, range 10-63)
static uint8_t g_motionThreshIndex = 3; // Motion threshold 18 (index 3, range 5-40)
static uint16_t g_frameIntervalMs = 100; // Frame interval in ms (10-5000)
static bool g_bleEnabled = true;        // BLE radio on/off toggle
static bool g_snapshotSaveEnabled = true; // Save still captures to SD if available
static uint16_t g_clipDurationSec = 60;   // length of one clip folder, in seconds
static bool g_haveStoredTuning = false;   // true when NVS holds a valid tuning block

// Resolution list, smallest first.
//
// Sizes come from esp32-camera's framesize_t. The old list labelled SXGA as
// 1600x1200, but SXGA is 1280x1024 and 1600x1200 is UXGA. The list also stopped
// at 2048x1536, below what the newer boards can do: Seeed now ships the Sense
// with an OV5640 (2592x1944), earlier boards had an OV3660 (2048x1536) or an
// OV2640 (1600x1200).
//
// The list is versioned in NVS (key "resVer"). Version 1 stored indices 0-8 in
// the old order, so loadAppSettingsFromNVS() maps them onto the new list.
static const framesize_t CAMERA_FRAMESIZE_OPTIONS[] = {
  FRAMESIZE_QQVGA,  // 0:  160x120
  FRAMESIZE_HQVGA,  // 1:  240x176
  FRAMESIZE_QVGA,   // 2:  320x240
  FRAMESIZE_VGA,    // 3:  640x480  (default)
  FRAMESIZE_SVGA,   // 4:  800x600
  FRAMESIZE_XGA,    // 5: 1024x768
  FRAMESIZE_HD,     // 6: 1280x720
  FRAMESIZE_SXGA,   // 7: 1280x1024
  FRAMESIZE_UXGA,   // 8: 1600x1200  OV2640 limit
  FRAMESIZE_QXGA,   // 9: 2048x1536  OV3660 limit
  FRAMESIZE_FHD,    // 10: 1920x1080
  FRAMESIZE_QHD,    // 11: 2560x1440
  FRAMESIZE_QSXGA,  // 12: 2560x1920
  FRAMESIZE_5MP     // 13: 2592x1944  OV5640 limit
};
#define CAMERA_RES_COUNT (sizeof(CAMERA_FRAMESIZE_OPTIONS) / sizeof(CAMERA_FRAMESIZE_OPTIONS[0]))

// Labels for the same indices. The UI reads these from /sensor, so the labels
// can never drift away from the driver's enum.
static const char* const CAMERA_FRAMESIZE_LABELS[] = {
  "QQVGA 160x120",  "HQVGA 240x176", "QVGA 320x240",  "VGA 640x480",
  "SVGA 800x600",   "XGA 1024x768",  "HD 1280x720",   "SXGA 1280x1024",
  "UXGA 1600x1200", "QXGA 2048x1536","FHD 1920x1080", "QHD 2560x1440",
  "QSXGA 2560x1920","5MP 2592x1944"
};
static_assert(sizeof(CAMERA_FRAMESIZE_LABELS) / sizeof(CAMERA_FRAMESIZE_LABELS[0]) ==
              CAMERA_RES_COUNT, "resolution labels must match the option list");

// ---------------------------------------------------------------------------
// Camera capability detection
// ---------------------------------------------------------------------------
// The Sense board has shipped with three sensors: OV2640 (1600x1200), OV3660
// (2048x1536) and now OV5640 (2592x1944). The camera module plugs into a
// connector and can be swapped, so the firmware must not assume one model.
//
// At boot we do two things:
//   1. read the sensor ID (PID) and name it, and
//   2. ask the driver for its largest working frame size by trying each size
//      from the biggest down. set_framesize() returns non-zero when the sensor
//      does not support a size, so this also works for an unknown future sensor
//      that nobody has hardcoded here.
//
// The result is cached in g_caps and used by the settings code and /sensor.
struct SensorCaps {
  uint16_t    pid;          // sensor ID from the driver
  const char* name;         // human-readable model
  uint8_t     maxResIndex;  // highest working index in CAMERA_FRAMESIZE_OPTIONS[]
  bool        psram;        // PSRAM present (needed for the big modes)
  bool        probed;       // true once detection has run
};
static SensorCaps g_caps = { 0, "unknown", 3, false, false };

static const char* sensorNameByPid(uint16_t pid) {
  switch (pid) {
    case OV5640_PID: return "OV5640";
    case OV3660_PID: return "OV3660";
    case OV2640_PID: return "OV2640";
    default:         return "unknown";
  }
}

static const char* sensorName() {
  if (g_caps.probed) return g_caps.name;
  sensor_t* s = esp_camera_sensor_get();
  return s ? sensorNameByPid(s->id.PID) : "unknown";
}

// Highest usable resolution index. Uses the boot-time probe when it has run,
// and otherwise falls back to the known limits of each sensor model.
static uint8_t sensorMaxResIndex() {
  if (g_caps.probed) return g_caps.maxResIndex;
  sensor_t* s = esp_camera_sensor_get();
  if (!s) return 3;  // VGA
  switch (s->id.PID) {
    case OV5640_PID: return 13;  // 2592x1944
    case OV3660_PID: return 9;   // 2048x1536
    case OV2640_PID: return 8;   // 1600x1200
    default:         return 3;   // VGA until probed
  }
}

// Run once after esp_camera_init(). Leaves the sensor at VGA so the first
// frames come quickly, then the stored settings are applied on top.
static void detectCameraCapabilities() {
  sensor_t* s = esp_camera_sensor_get();
  g_caps.psram = psramFound();

  if (!s) {
    g_caps.name = "none";
    g_caps.maxResIndex = 3;
    g_caps.probed = true;
    Serial.println("[cap] no sensor reported by the driver");
    return;
  }

  g_caps.pid  = s->id.PID;
  g_caps.name = sensorNameByPid(s->id.PID);

  // Probe from the largest size down to QQVGA. The first size the driver
  // accepts is the real limit of the fitted camera.
  int highest = 0;
  for (int i = (int)CAMERA_RES_COUNT - 1; i >= 0; i--) {
    if (s->set_framesize(s, CAMERA_FRAMESIZE_OPTIONS[i]) == 0) {
      highest = i;
      break;
    }
  }

  // Without PSRAM the large modes have nowhere to live; the CameraWebServer
  // example caps at SVGA in that case. Treat SVGA as the limit here too.
  if (!g_caps.psram && highest > 4) highest = 4;

  g_caps.maxResIndex = (uint8_t)highest;
  g_caps.probed      = true;

  // Back to VGA after probing so startup is fast and memory is predictable.
  s->set_framesize(s, CAMERA_FRAMESIZE_OPTIONS[3]);

  Serial.printf("[cap] sensor %s (PID 0x%04X) psram=%s, top mode %s (index %u of 0-%u)\n",
                g_caps.name, (unsigned)g_caps.pid, g_caps.psram ? "yes" : "no",
                CAMERA_FRAMESIZE_LABELS[g_caps.maxResIndex],
                (unsigned)g_caps.maxResIndex, (unsigned)(CAMERA_RES_COUNT - 1));
}

// Keep the stored resolution inside what the fitted sensor can do.
static void clampResolutionToSensor() {
  if (g_resolutionIndex > sensorMaxResIndex()) g_resolutionIndex = 3;  // VGA
}

// ---------------------------------------------------------------------------
// Image / sensor tuning
// ---------------------------------------------------------------------------
// Motion detection reconfigures the sensor to grayscale and back, and the
// OV2640 driver resets its registers on a pixformat change. Every restore into
// JPEG mode therefore re-applies this entire block, otherwise a motion check
// would silently discard whatever the user configured.
struct SensorSettings {
  int8_t   brightness     = 0;     // -2..2
  int8_t   contrast       = 0;     // -2..2
  int8_t   saturation     = 0;     // -2..2
  int8_t   sharpness      = 0;     // -3..3
  int8_t   denoise        = 0;     // 0..8
  int8_t   ae_level       = 0;     // -2..2
  uint8_t  special_effect = 0;     // 0..6
  uint8_t  wb_mode        = 0;     // 0..4
  uint8_t  gainceiling    = 0;     // 0..6
  uint8_t  agc_gain       = 0;     // 0..30
  int16_t  ae_value       = 204;   // 0..1200
  bool     awb            = true;  // auto white balance
  bool     awb_gain       = true;
  bool     aec            = true;  // auto exposure control
  bool     aec2           = false; // DSP auto exposure
  bool     agc            = true;  // auto gain control
  bool     bpc            = false; // black pixel correction
  bool     wpc            = true;  // white pixel correction
  bool     raw_gma        = true;
  bool     lenc           = true;  // lens correction
  bool     dcw            = true;  // downsize enable
  bool     hmirror        = false;
  bool     vflip          = false;
  bool     colorbar       = false;
};
static SensorSettings g_sensor;

// NVS persistence for the tuning block. The magic + size check means a firmware
// that adds fields simply falls back to defaults instead of reading garbage.
static const uint32_t SENSOR_BLOB_MAGIC = 0x58435331;  // "XCS1"
struct SensorBlob {
  uint32_t       magic;
  SensorSettings s;
};

static uint32_t g_snapshotCounter = 0;

// Recording behavior
static const uint8_t  MAX_CLIPS          = 10;             // keep last N clip folders (unless protected)
// Clip length is a user setting; see g_clipDurationSec.

// Camera settings (normal mode: stream + record JPEG)
static const framesize_t CAMERA_FRAMESIZE = FRAMESIZE_VGA; // 640x480


static const int CAMERA_QUALITY_OPTIONS[] = {
  10, 11, 12, 15, 18, 25, 35, 50, 63  // 9 options, index 0-8
};

static const int CAMERA_MOTION_THRESHOLD_OPTIONS[] = {
  5, 10, 15, 18, 20, 25, 30, 35, 40  // 9 options, index 0-8
};
static const int CAMERA_JPEG_QUALITY      = 15;             // 10-63 (lower=better), default 15
// Typical: 15-20 for outdoor, 10-12 for low-light
static const int CAMERA_FB_COUNT          = 2;

// Motion detection settings
static const uint32_t MOTION_CHECK_MS    = 250;            // how often to check
static uint32_t MOTION_THRESHOLD         = 18;             // higher = less sensitive
static const uint32_t POST_MOTION_MS     = 10UL * 1000UL;  // keep recording this long after motion stops
// A check counts as motion only when the average change passes
// MOTION_THRESHOLD *and* at least this share of pixels jumped by at least
// MOTION_CHANGED_DELTA grey levels, on MOTION_STREAK_NEEDED checks in a row.
// A lighting or exposure shift moves the average but barely any single pixel
// jumps that far; a hand in front of the lens does both, for many checks in
// a row. On the bench the looser rule fired again and again at an idle,
// empty desk, so the extra conditions are what keep the camera quiet.
//
// Measured bench fix: at an idle desk the sensor/exposure noise alone put
// more than 2% of sampled pixels past the jump delta (on this board at
// threshold 40 too), so MOTION_CHANGED_PCT was raised from 2 to 5. Raising
// the user threshold alone did not help because the mean and the noisy
// changed share rose together; the share gate itself had to move.
//
// Hardware test status (honest): with this gate the idle-desk test passed --
// motion on, nobody moving, for 30 s and more, frames stayed frozen and
// motionUntil stayed 0. The positive test -- waving a hand in front of the
// lens and confirming it triggers, fills frames, and stops about
// POST_MOTION_MS later -- has NOT been verified on hardware yet. Do not
// treat the trigger path as proven until that test is done.
static const uint8_t  MOTION_CHANGED_DELTA = 32;  // one pixel must jump by this much (0-255)
static const uint8_t  MOTION_CHANGED_PCT   = 5;   // ...and at least this percent of pixels must jump
static const uint8_t  MOTION_STREAK_NEEDED = 2;   // qualifying checks in a row before motion counts
// Quiet-start rule: a new motion window may only open after this many
// consecutive non-motion checks (about 3 seconds at 250 ms per check). This
// stops the burst of noisy frames right after boot, a pixformat switch, or
// a light step from opening a recording; only a scene that was quiet first
// and then changed counts as the start of real motion. Once a window is
// open it stays open while motion frames keep coming (see g_motionWindowOpen
// in motionCheckAndUpdate()), so sustained movement keeps recording without
// having to re-earn the quiet run.
static const uint8_t  MOTION_QUIET_START_CHECKS = 12;  // quiet checks needed before a new window may open

// Motion capture mode (for detection only)
static const framesize_t MOTION_FRAMESIZE = FRAMESIZE_QQVGA; // 160x120

// SD (SPI) pins for XIAO ESP32-S3
#define SD_CS    21
#define SD_MOSI  9
#define SD_MISO  8
#define SD_SCK   7

// =========================
// XIAO ESP32-S3 Sense camera pins
// =========================
#define PWDN_GPIO_NUM     -1
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM     10
#define SIOD_GPIO_NUM     40
#define SIOC_GPIO_NUM     39
#define Y9_GPIO_NUM       48
#define Y8_GPIO_NUM       11
#define Y7_GPIO_NUM       12
#define Y6_GPIO_NUM       14
#define Y5_GPIO_NUM       16
#define Y4_GPIO_NUM       18
#define Y3_GPIO_NUM       17
#define Y2_GPIO_NUM       15
#define VSYNC_GPIO_NUM    38
#define HREF_GPIO_NUM     47
#define PCLK_GPIO_NUM     13

// =========================
// Globals
// =========================
static httpd_handle_t httpd        = NULL;  // plain HTTP (port 80)
static httpd_handle_t httpd_secure = NULL;  // HTTPS   (port 443)
static bool           g_httpsActive = false;  // true when port 443 is listening

// Defined near the settings handlers; the control handler saves through it.
static void saveAppSettingsToNVS();

// Number of URI handlers we register (keep in sync with registerHandlers()).
// 12 pages, 21 API entries (settings and power take two verbs each) and 6
// captive-portal probes.
#define XIAOCAM_URI_COUNT 41

// Set to true once an SD card mounts successfully. When false, the camera
// and web UI still work; recording/motion are skipped and the /clips and
// /download endpoints report the card as missing.
static bool     g_sdAvailable     = false;

static bool     g_recordingEnabled = true;
static uint8_t  g_currentClipIndex = 0;
static uint32_t g_clipStartMs      = 0;
static uint32_t g_lastFrameMs      = 0;
static uint32_t g_frameCounter     = 0;

static uint32_t g_lastMotionCheckMs = 0;
static uint32_t g_motionActiveUntil = 0;
static uint8_t  g_motionStreak      = 0;  // qualifying motion checks in a row (see MOTION_STREAK_NEEDED)
static uint8_t  g_motionQuietChecks = 0;  // consecutive non-motion checks (quiet-start rule, capped)
static bool     g_motionWindowOpen  = false;  // true while a triggered motion window is still being fed by motion frames

static char g_currentClipDir[16] = {0}; // "/rec_000"

// Motion buffer (QQVGA 160x120 = 19200 bytes)
static uint8_t* g_prevGray = nullptr;
static size_t   g_prevGrayLen = 0;

// Mutexes: SD and camera are shared between the main loop, HTTP server
// tasks, and motion detection. All access must be serialized.
static SemaphoreHandle_t g_sd_mutex    = xSemaphoreCreateMutex();
static SemaphoreHandle_t g_cam_mutex   = xSemaphoreCreateMutex();


// =========================
// Helpers: SD / filesystem
// =========================
static void makeClipDirName(uint8_t idx, char* out, size_t outLen) {
  snprintf(out, outLen, "/rec_%03u", (unsigned)idx);
}

// Caller must hold g_sd_mutex (or otherwise serialize SD access).
static bool isClipProtectedUnlocked(const char* clipDir) {
  if (!g_sdAvailable) return false;
  if (!clipDir || !clipDir[0]) return false;
  String p = String(clipDir) + "/PROTECT";
  return SD.exists(p.c_str());
}

static bool isClipProtected(const char* clipDir) {
  if (!g_sdAvailable) return false;
  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) != pdTRUE) return false;
  bool prot = isClipProtectedUnlocked(clipDir);
  xSemaphoreGive(g_sd_mutex);
  return prot;
}

static bool ensureDir(const char* path) {
  if (!g_sdAvailable) return false;
  if (SD.exists(path)) return true;
  return SD.mkdir(path);
}

// Internal: caller must hold g_sd_mutex (recursive-safe, no locking inside)
static bool _deleteDirectoryRecursiveUnlocked(const char* dirPath) {
  if (!g_sdAvailable) return false;
  File dir = SD.open(dirPath);
  if (!dir) return false;
  if (!dir.isDirectory()) {
    dir.close();
    return false;
  }

  File entry;
  while ((entry = dir.openNextFile())) {
    String fullPath = String(dirPath) + "/" + entry.name();
    if (entry.isDirectory()) {
      entry.close();
      _deleteDirectoryRecursiveUnlocked(fullPath.c_str());
    } else {
      entry.close();
      SD.remove(fullPath.c_str());
    }
  }
  dir.close();

  return SD.rmdir(dirPath);
}

static bool deleteDirectoryRecursive(const char* dirPath) {
  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) != pdTRUE) return false;
  bool ok = _deleteDirectoryRecursiveUnlocked(dirPath);
  xSemaphoreGive(g_sd_mutex);
  return ok;
}

static bool deleteOldestUnprotectedClipToMakeRoom(uint8_t targetIndexToOverwrite) {
  if (!g_sdAvailable) return true; // pretend rotation ok; we just skip recording
  char dirName[16];
  makeClipDirName(targetIndexToOverwrite, dirName, sizeof(dirName));

  if (!SD.exists(dirName)) return true;

  if (isClipProtected(dirName)) {
    // delete any other unprotected clip
    for (uint8_t i = 0; i < MAX_CLIPS; i++) {
      char scanDir[16];
      makeClipDirName(i, scanDir, sizeof(scanDir));
      if (SD.exists(scanDir) && !isClipProtected(scanDir)) {
        return deleteDirectoryRecursive(scanDir);
      }
    }
    // all protected
    return false;
  }

  return deleteDirectoryRecursive(dirName);
}

static bool startNewClip(uint8_t newIndex) {
  if (!g_sdAvailable) {
    // Nothing to record into; keep indices stable so future SD mount still
    // works (clip start timestamp resets to now so rotation schedules correctly).
    g_currentClipIndex = newIndex;
    makeClipDirName(g_currentClipIndex, g_currentClipDir, sizeof(g_currentClipDir));
    g_frameCounter = 0;
    g_clipStartMs  = millis();
    return true;
  }
  if (!deleteOldestUnprotectedClipToMakeRoom(newIndex)) {
    Serial.println("ERROR: All clips protected or cannot free space; cannot rotate.");
    return false;
  }

  g_currentClipIndex = newIndex;
  makeClipDirName(g_currentClipIndex, g_currentClipDir, sizeof(g_currentClipDir));

  if (!ensureDir(g_currentClipDir)) {
    Serial.println("ERROR: Failed to create clip directory.");
    return false;
  }

  g_frameCounter = 0;
  g_clipStartMs  = millis();

  Serial.printf("Started clip: %s\n", g_currentClipDir);
  return true;
}

// BLE write callback for capture trigger
class TriggerWriteCallbacks : public BLECharacteristicCallbacks {
  // NimBLE passes the connection info as a second argument; it is not needed
  // for a simple trigger.
  void onWrite(BLECharacteristic* pChar, BLEConnInfo& connInfo) override {
    (void)connInfo;
    String value = pChar->getValue().c_str();
    if (value.length() > 0) {
      // Write received - trigger a new clip
      uint8_t nextIdx = (g_currentClipIndex + 1) % MAX_CLIPS;
      startNewClip(nextIdx);
      Serial.println("Capture trigger via BLE");
    }
  }
};

// =========================
// Joining a Wi-Fi network
// =========================

// Reason code of the last failed station attempt, straight from the Wi-Fi
// driver. 2 = AUTH_EXPIRE (usually a wrong password), 15 = 4WAY_HANDSHAKE_TIMEOUT
// (wrong password or an AP that rejects PMF), 201 = NO_AP_FOUND. The serial log
// and the app both read this, so a failed setup says why instead of nothing.
static volatile int g_lastDiscReason = 0;
static volatile bool g_joinInProgress = false;
static String g_joinError;

// Counter of join requests. A join sweep can run for tens of seconds, and a
// second request (the user fixed a typo and pressed Send again) arrives while
// the first one is still running. Each sweep takes its own number and touches
// the shared state only while that number is still the newest one; otherwise a
// late, failed sweep would report "could not join" for a network the camera has
// already left, or report itself done while a newer join is still working.
static volatile uint32_t g_joinToken = 0;

// Set once mDNS is running. The name is started only when the camera is a
// client on a home network: on its own access point the address is always
// 192.168.4.1, and the 6 KB that mDNS takes are needed for serving pages.
static bool g_mdnsStarted = false;
static void startMdns();

// The security settings that have joined this network before, one bit per
// attempt, kept in NVS.
//
// One router can accept different settings on different boots: on this board
// WPA3 with protected frames worked on one boot, WPA2 with protected frames on
// the next, because a refused attempt comes back as reason 202 or 2 depending
// on timing. Remembering only the last good setting was not enough, so every
// setting that has ever joined is remembered and tried before the others. The
// set is only a hint: the full list is still tried, in order, after it.
static uint8_t g_joinGood = 0;
static bool g_joinGoodLoaded = false;
#define JOIN_GOOD_KEY "authok"     // NVS key; 15 characters is the limit
#define JOIN_OLD_KEY  "authmode"   // single index saved by the first version

// Read the remembered set once per boot. isKey() comes first because getUChar()
// on a key that is not there writes an error to the log, and the log needs
// about 700 bytes of stack, which this task does not have to spare.
static void loadJoinGood() {
  if (g_joinGoodLoaded) return;
  g_joinGoodLoaded = true;
  Preferences prefs;
  if (!prefs.begin("wificfg", true)) return;
  if (prefs.isKey(JOIN_GOOD_KEY)) {
    g_joinGood = prefs.getUChar(JOIN_GOOD_KEY, 0);
  } else if (prefs.isKey(JOIN_OLD_KEY)) {
    // Older firmware saved a single index; keep what it learned.
    const int8_t v = prefs.getChar(JOIN_OLD_KEY, -1);
    if (v >= 0 && v < 8) g_joinGood = (uint8_t)(1u << v);
  }
  prefs.end();
}

// Write the set back. The value is written only when it changes, so a normal
// boot does not touch the flash.
static void saveJoinGood() {
  Preferences prefs;
  if (!prefs.begin("wificfg", false)) return;
  prefs.putUChar(JOIN_GOOD_KEY, g_joinGood);
  prefs.end();
}

// Tries every security mode a home router may use, and stops at the first that
// works. The setting that worked last time is tried first; the rest follow in
// the fixed order below. The order matters: WPA3-only access points reject a
// plain WPA2 attempt with AUTH_EXPIRE, and older WPA2 access points reject a
// WPA3 attempt the same way, so one single mode cannot serve both.

// What was tried and removed (2026-12-12): a second sweep after 5 s, moving
// the setup AP to the home channel, a set_config retry loop and a 3 s backoff
// on leave reasons. In repeated cold boots the camera still failed the same
// way (reasons 2, 4, 8, 36), so none of it is kept. The full evidence is in the
// README known-issue section.

// What changed in the cold-boot join (2026-12-15, from public bug reports and
// the board log):
//  - The join scans for every radio that carries the network name and tries
//    each one. On the test network the strongest radio (channel 2, WPA2/WPA3
//    mixed) refused every try with reason 2, while a weaker plain-WPA2 radio
//    with the same name (channel 11) joined in 1-2 s. A radio with one clear
//    security mode is tried before a mixed-mode one.
//  - The setup AP is moved to the target radio's channel before each try. The
//    ESP32-S3 has one radio; with the AP left on channel 6 the channel-11 join
//    failed in 4 of 5 boots (reasons 4, 36, 0), and with both on the same
//    channel 5 of 5 boots joined in the first run. Later boots still failed
//    now and then when the weaker radio itself gave no answer or no DHCP
//    address (see the README known-issue section).
//  - Modem sleep stays off (the Arduino core turns it back on in its own
//    station-start event), station bandwidth is HT20 (mdb-esp32-cashless
//    issue #64) and Wi-Fi power is 8.5 dBm (arduino-esp32 issues #6767 and
//    #8770). These settings alone did not fix the test network (reason 2
//    stayed), but they are the values those reports found reliable.

// One radio (access point) that carries the network name we want to join.
struct JoinRadio {
  uint8_t bssid[6];
  uint8_t channel;
  int8_t  rssi;
  uint8_t auth;   // wifi_auth_mode_t reported by the scan
  uint8_t bw;     // bandwidth reported by the scan (1 = HT20, 2 = HT40)
};

// Order in which radios are tried: a radio with one clear security mode (plain
// WPA2 or plain WPA3) comes before a WPA2/WPA3 mixed-mode radio, because the
// mixed mode has more ways to refuse a join. On the test network the mixed
// channel-2 radio refused every try (reason 2), while the plain WPA2
// channel-11 radio joined when it was tried first. Open and unknown types
// come last.
static uint8_t joinRadioRank(uint8_t auth) {
  switch ((wifi_auth_mode_t)auth) {
    case WIFI_AUTH_WPA2_PSK:
    case WIFI_AUTH_WPA_WPA2_PSK:
    case WIFI_AUTH_WPA3_PSK:      return 0;
    case WIFI_AUTH_WPA2_WPA3_PSK: return 1;
    default:                      return 2;
  }
}

// Ask the radio which access points carry this name. A mesh, an extender or a
// router with two 2.4 GHz radios can publish the same name from more than one
// box. Returns the number of radios found, best first (clear security mode,
// then strongest); 0 when the scan finds none (hidden name, scan failure).
static uint8_t scanJoinRadios(const String &ssid, JoinRadio *out, uint8_t maxOut) {
  if (maxOut == 0) return 0;
  wifi_scan_config_t sc;
  memset(&sc, 0, sizeof(sc));
  sc.ssid = (uint8_t *)ssid.c_str();
  sc.show_hidden = true;
  sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
  // Dwell per channel. 60-150 ms missed the weaker radio on one boot, so the
  // window is a little longer; the scan runs once before each join.
  sc.scan_time.active.min = 100;
  sc.scan_time.active.max = 250;
  if (esp_wifi_scan_start(&sc, true) != ESP_OK) return 0;

  uint16_t n = 0;
  esp_wifi_scan_get_ap_num(&n);
  if (n == 0) {
    esp_wifi_clear_ap_list();
    return 0;
  }
  if (n > 8) n = 8;   // the scan is filtered to one name; 8 is plenty
  wifi_ap_record_t *recs = (wifi_ap_record_t *)malloc(n * sizeof(wifi_ap_record_t));
  if (!recs) {
    esp_wifi_clear_ap_list();
    return 0;
  }
  if (esp_wifi_scan_get_ap_records(&n, recs) != ESP_OK) {
    free(recs);
    esp_wifi_clear_ap_list();
    return 0;
  }

  uint8_t found = 0;
  for (uint16_t i = 0; i < n && found < maxOut; i++) {
    if (strncmp((const char *)recs[i].ssid, ssid.c_str(), 32) != 0) continue;
    memcpy(out[found].bssid, recs[i].bssid, 6);
    out[found].channel = recs[i].primary;
    out[found].rssi = recs[i].rssi;
    out[found].auth = (uint8_t)recs[i].authmode;
    out[found].bw = (uint8_t)recs[i].bandwidth;
    found++;
  }
  free(recs);
  esp_wifi_clear_ap_list();

  // Clear security mode first, then strongest first (simple bubble sort over
  // at most a few entries).
  for (uint8_t i = 0; i + 1 < found; i++) {
    for (uint8_t j = 0; j + 1 < found - i; j++) {
      const uint8_t ra = joinRadioRank(out[j].auth);
      const uint8_t rb = joinRadioRank(out[j + 1].auth);
      if (ra > rb || (ra == rb && out[j].rssi < out[j + 1].rssi)) {
        JoinRadio tmp = out[j];
        out[j] = out[j + 1];
        out[j + 1] = tmp;
      }
    }
  }
  return found;
}

// Can a station setting connect to a radio whose scan security is `apAuth`?
// Used to skip settings the radio cannot accept, so a wrong pair is not
// waited on for 8 s. Unknown types return false and let the plain sweep try.
static bool authFits(wifi_auth_mode_t apAuth, wifi_auth_mode_t staAuth) {
  switch (apAuth) {
    case WIFI_AUTH_OPEN:          return staAuth == WIFI_AUTH_OPEN;
    case WIFI_AUTH_WPA3_PSK:      return staAuth == WIFI_AUTH_WPA3_PSK;
    case WIFI_AUTH_WPA2_PSK:
    case WIFI_AUTH_WPA_PSK:
    case WIFI_AUTH_WPA_WPA2_PSK:  return staAuth == WIFI_AUTH_WPA2_PSK;
    case WIFI_AUTH_WPA2_WPA3_PSK: return staAuth == WIFI_AUTH_WPA3_PSK ||
                                         staAuth == WIFI_AUTH_WPA2_PSK;
    default:                      return false;
  }
}
static bool joinNetwork(const String &ssid, const String &pass, const char *tag) {
  if (ssid.length() == 0) return false;

  // Radio settings from public bug reports, kept for reliability: the Arduino
  // core's station-start handler turns modem sleep back on by default
  // (WiFiGeneric.cpp: WIFI_PS_MIN_MODEM), and the default 19.5 dBm transmit
  // power is reported too hot for the XIAO's small antenna when the router is
  // near. setup() also sets these; they are repeated here because a join can
  // start from /connect or Bluetooth later. See the block above for what
  // actually fixed the test network.
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);
  // 20 MHz on the station too. The ESP32-S3 station defaults to HT40, and the
  // OpenWrt/Ubiquiti router report (mdb-esp32-cashless issue #64) shows routers
  // dropping ESP32-S3 auth frames on a 40 MHz 2.4 GHz channel. HT20 matches the
  // setup AP and works with every router.
  esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);

  struct Attempt {
    wifi_auth_mode_t auth;
    bool pmfRequired;
    const char *label;
  };
  static const Attempt attempts[] = {
    {WIFI_AUTH_WPA3_PSK, true,  "WPA3-SAE, protected frames required"},
    {WIFI_AUTH_WPA3_PSK, false, "WPA3-SAE, protected frames optional"},
    {WIFI_AUTH_WPA2_PSK, false, "WPA2-PSK, protected frames optional"},
    {WIFI_AUTH_WPA2_PSK, true,  "WPA2-PSK, protected frames required"},
    {WIFI_AUTH_OPEN,     false, "open network"},
  };

  loadJoinGood();

  const uint32_t token = ++g_joinToken;
  g_joinInProgress = true;
  g_joinError = "";

  // Build the try order: every setting that has worked before, then the rest.
  const uint8_t total = (uint8_t)(sizeof(attempts) / sizeof(attempts[0]));
  uint8_t order[sizeof(attempts) / sizeof(attempts[0])];
  uint8_t count = 0;
  for (uint8_t i = 0; i < total; i++) {
    if (g_joinGood & (1u << i)) order[count++] = i;
  }
  const uint8_t knownCount = count;
  for (uint8_t i = 0; i < total; i++) {
    if (!(g_joinGood & (1u << i))) order[count++] = i;
  }
  if (knownCount) {
    Serial.printf("[wifi] settings that worked before: %u; trying those first\n",
                  (unsigned)knownCount);
  }

  // One connect try with one setting, optionally tied to one radio (channel
  // and BSSID). Returns true when joined; sets `replaced` when a newer request
  // took over meanwhile.
  bool replaced = false;
  auto trySetting = [&](const Attempt &a, uint8_t modeIndex, const JoinRadio *pin) -> bool {
    // A newer request replaced this one: stop here and leave the state to it.
    if (token != g_joinToken) {
      replaced = true;
      return false;
    }

    // Stop the previous try before the next config. A 200 ms pause is enough
    // on the bench: a longer wait for a disconnect event made no difference to
    // the join result and slowed every failed sweep.
    g_lastDiscReason = 0;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));

    // The ESP32-S3 has one radio for both the setup AP and the station. In
    // AP+STA mode it can only be on one channel at a time, so put the setup
    // AP on the same channel as the radio we are about to join. Without this
    // the station has to hop between the setup AP channel (6) and the target
    // channel for every auth and assoc frame, and replies were missed
    // (reasons 4, 36, 0). The setup AP is still there on the new channel.
    if (pin) {
      esp_wifi_set_channel(pin->channel, WIFI_SECOND_CHAN_NONE);
      vTaskDelay(pdMS_TO_TICKS(100));
    }

    wifi_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strncpy((char *)cfg.sta.ssid, ssid.c_str(), sizeof(cfg.sta.ssid) - 1);
    strncpy((char *)cfg.sta.password, pass.c_str(), sizeof(cfg.sta.password) - 1);
    cfg.sta.threshold.authmode = a.auth;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = a.pmfRequired;
    cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;   // accept both SAE hash methods
    if (pin) {
      cfg.sta.channel = pin->channel;
      memcpy(cfg.sta.bssid, pin->bssid, 6);
      cfg.sta.bssid_set = true;
      Serial.printf("[wifi] trying '%s' as %s at %02X:%02X:%02X:%02X:%02X:%02X ch%u",
                    ssid.c_str(), a.label,
                    pin->bssid[0], pin->bssid[1], pin->bssid[2],
                    pin->bssid[3], pin->bssid[4], pin->bssid[5],
                    (unsigned)pin->channel);
    } else {
      Serial.printf("[wifi] trying '%s' as %s", ssid.c_str(), a.label);
    }
    esp_err_t e = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (e != ESP_OK) {
      Serial.printf(" -> set_config=0x%x\n", e);
      return false;
    }
    e = esp_wifi_connect();
    if (e != ESP_OK) {
      Serial.printf(" -> connect=0x%x\n", e);
      return false;
    }

    // 8 s for the radio exchange (auth, association, address). A refused
    // setting answers in about 2 s, but the router that this was tested on
    // also takes 4-6 s to finish a WPA3 handshake, so a shorter wait caused
    // failures that the longer one did not. A try that is still associated but
    // has no address at 8 s is cut and retried once (see the loop below).
    const uint32_t t0 = millis();
    while (millis() - t0 < 8000) {
      if (WiFi.status() == WL_CONNECTED) {
        Serial.printf(" -> joined at %s after %lu ms\n",
                      WiFi.localIP().toString().c_str(),
                      (unsigned long)(millis() - t0));
        if (token == g_joinToken) {
          g_joinInProgress = false;
          g_joinError = "";
          if (!(g_joinGood & (1u << modeIndex))) {   // new setting learned
            g_joinGood |= (uint8_t)(1u << modeIndex);
            saveJoinGood();
          }
        }
        startMdns();   // the name works on a real network
        return true;
      }
      if (token != g_joinToken) {   // replaced while waiting
        replaced = true;
        return false;
      }
      vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (WiFi.status() != WL_CONNECTED) {
      // Extra detail for a silent try: status says what the Arduino layer
      // thinks, linked says whether the driver is associated already.
      wifi_ap_record_t info;
      const bool linked = (esp_wifi_sta_get_ap_info(&info) == ESP_OK);
      Serial.printf(" [status=%d linked=%d]", (int)WiFi.status(), linked ? 1 : 0);
    }
    Serial.printf(" -> failed after %lu ms (reason %d)\n",
                  (unsigned long)(millis() - t0), (int)g_lastDiscReason);
    return false;
  };

  // Find every radio that carries this name, best first (clear security mode,
  // then strongest), and try each one. The strongest radio is not always the
  // one that accepts the join: on the test network it answered every try with
  // reason 2 while a second radio with the same name joined in 1-2 s. The scan
  // result also says which security modes each radio can accept, so a wrong
  // pair is skipped, not waited out.
  JoinRadio radios[4];
  const uint8_t radioCount = scanJoinRadios(ssid, radios, 4);
  uint8_t bestRank = 0;
  if (radioCount) {
    uint8_t fits[4][sizeof(attempts) / sizeof(attempts[0])];
    uint8_t fitsCount[4] = {0};
    for (uint8_t t = 0; t < radioCount; t++) {
      Serial.printf("[wifi] radio %u: %02X:%02X:%02X:%02X:%02X:%02X ch%u rssi %d auth %u bw %u\n",
                    (unsigned)(t + 1),
                    radios[t].bssid[0], radios[t].bssid[1], radios[t].bssid[2],
                    radios[t].bssid[3], radios[t].bssid[4], radios[t].bssid[5],
                    (unsigned)radios[t].channel, (int)radios[t].rssi,
                    (unsigned)radios[t].auth, (unsigned)radios[t].bw);
      for (uint8_t k = 0; k < count; k++) {
        const Attempt &a = attempts[order[k]];
        // A password is never sent to an open network.
        if (a.auth == WIFI_AUTH_OPEN && pass.length() > 0) continue;
        if (!authFits((wifi_auth_mode_t)radios[t].auth, a.auth)) continue;
        fits[t][fitsCount[t]++] = order[k];
      }
      if (fitsCount[t] > bestRank) bestRank = fitsCount[t];
    }
    // Best setting of each radio first (best radio first), then the next
    // setting, so a silent radio costs one try instead of four before the next
    // radio gets its turn. The best pair gets a second try when the first try
    // ended with no answer (reason 0), an expired association (reason 4), or
    // our own disconnect after a stalled try (reason 8): those are transient,
    // and the same pair joined in 1-2 s on the next boot. A clear refusal
    // (reason 2, 15, 202, 210) is not retried.
    for (uint8_t rank = 0; rank < bestRank; rank++) {
      for (uint8_t t = 0; t < radioCount; t++) {
        if (rank >= fitsCount[t]) continue;
        const uint8_t modeIndex = fits[t][rank];
        const uint8_t tryCount = (rank == 0 && t == 0) ? 2 : 1;
        for (uint8_t n = 0; n < tryCount; n++) {
          if (trySetting(attempts[modeIndex], modeIndex, &radios[t])) return true;
          if (replaced) {
            Serial.println("[wifi] sweep replaced by a newer request");
            return false;
          }
          // Reason 8 is our own disconnect after a stalled try (no address),
          // so it is as transient as reason 0 or 4.
          if (n + 1 < tryCount && g_lastDiscReason != 0 &&
              g_lastDiscReason != 4 && g_lastDiscReason != 8) break;
        }
      }
    }
    // Every setting these radios accept was tried. A plain sweep now would
    // only repeat the same radios and modes, so go straight to the failure.
    if (bestRank > 0) {
      if (token == g_joinToken) {
        // The remembered set is kept on purpose. This router sometimes answers
        // "auth expire" to a setting that worked a minute ago, and clearing the
        // set would then throw away what the camera had learned.
        g_joinInProgress = false;
        g_joinError = String("Could not join '") + ssid + "' (reason " + String((int)g_lastDiscReason) + ")";
        Serial.printf("[%s] %s\n", tag, g_joinError.c_str());
      }
      return false;
    }
  }

  // No radio list (hidden name, scan failed) or a security type the scan list
  // does not cover: the plain sweep in remembered order, with the driver
  // choosing the radio.
  for (uint8_t k = 0; k < count; k++) {
    const uint8_t modeIndex = order[k];
    const Attempt &a = attempts[modeIndex];
    // An open network is only tried when no password was given, and a password
    // is never sent to an open network.
    if (a.auth == WIFI_AUTH_OPEN && pass.length() > 0) continue;
    if (trySetting(a, modeIndex, nullptr)) return true;
    if (replaced) {
      Serial.println("[wifi] sweep replaced by a newer request");
      return false;
    }
  }

  // Report the failure only if nobody asked for a newer network meanwhile.
  if (token == g_joinToken) {
    // The remembered set is kept on purpose. This router sometimes answers
    // "auth expire" to a setting that worked a minute ago, and clearing the
    // set would then throw away what the camera had learned.
    g_joinInProgress = false;
    g_joinError = String("Could not join '") + ssid + "' (reason " + String((int)g_lastDiscReason) + ")";
    Serial.printf("[%s] %s\n", tag, g_joinError.c_str());
  }
  return false;
}

// Join the network the app just sent. Runs in its own task: WiFi.begin() and the
// wait for an address would otherwise block the BLE stack.
static void bleJoinTask(void *arg) {
  (void)arg;
  Preferences prefs;
  if (!prefs.begin("wificfg", true)) { vTaskDelete(NULL); return; }
  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  prefs.end();

  if (ssid.length() == 0) { vTaskDelete(NULL); return; }

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);   // keep the access point up while joining
  vTaskDelay(pdMS_TO_TICKS(100));

  if (joinNetwork(ssid, pass, "ble")) {
    g_apMode = false;       // station is the primary link now
  } else if (g_joinInProgress) {
    // The app sent another pair while this one was running; that one reports.
    Serial.println("[ble] a newer join request took over");
  } else {
    Serial.println("[ble] access point stays up for another try");
  }
  g_bleSsid = "";   // do not keep the name longer than needed
  vTaskDelete(NULL);
}

// The app writes the SSID first, then the password. The second write is what
// starts the join, so a half-typed pair never gets used.
// A network name is at most 32 bytes and a password at most 63, so anything
// longer is refused instead of being cut short without a word.
class WifiSsidCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* pChar, BLEConnInfo& connInfo) override {
    (void)connInfo;
    const String value = pChar->getValue().c_str();
    if (value.length() == 0 || value.length() > 32) {
      Serial.printf("[ble] network name refused (%u bytes)\n", (unsigned)value.length());
      return;
    }
    g_bleSsid = value;
    Serial.printf("[ble] network name set (%u bytes)\n", (unsigned)g_bleSsid.length());
  }
};

class WifiPassCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* pChar, BLEConnInfo& connInfo) override {
    (void)connInfo;
    if (g_bleSsid.length() == 0) {
      Serial.println("[ble] password without a network name; ignored");
      return;
    }
    const String pass = pChar->getValue().c_str();
    if (pass.length() > 63) {
      Serial.printf("[ble] password refused (%u bytes)\n", (unsigned)pass.length());
      return;
    }

    Preferences prefs;
    if (prefs.begin("wificfg", false)) {
      prefs.putString("ssid", g_bleSsid);
      prefs.putString("pass", pass);
      prefs.end();
    }
    Serial.printf("[ble] wifi credentials for '%s' (%u-char password)\n",
                  g_bleSsid.c_str(), (unsigned)pass.length());
    xTaskCreate(bleJoinTask, "ble_join", 4096, NULL, 1, NULL);
  }
};

static bool saveCurrentFrameAsJpg(camera_fb_t* fb) {
  if (!fb || fb->format != PIXFORMAT_JPEG) return true; // nothing to drop without SD
  if (!g_sdAvailable) return true; // recording is disabled; silently skip frame
  if (!g_snapshotSaveEnabled) return true; // snapshot saving disabled

  char path[64];
  snprintf(path, sizeof(path), "%s/frame_%06lu.jpg", g_currentClipDir, (unsigned long)g_frameCounter);

  // Keep the whole open/write/close sequence under the SD lock; letting other
  // tasks (HTTP, tar download) touch the card mid-write corrupts FatFS.
  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) != pdTRUE) return false;
  File f = SD.open(path, FILE_WRITE);
  // Remember whether the file opened BEFORE close(). A closed File reads as
  // false, so testing it after close() made every save look like a failure:
  // the frame counter never moved, every frame overwrote frame_000000.jpg, and
  // the log filled with "WARN: Failed to save frame to SD".
  const bool opened = (bool)f;
  size_t written = 0;
  if (opened) {
    written = f.write(fb->buf, fb->len);
    f.close();
    if (written != fb->len) SD.remove(path);
  }
  xSemaphoreGive(g_sd_mutex);

  if (!opened || written != fb->len) return false;

  g_frameCounter++;
  return true;
}

// =========================
// TAR streaming (single-click download)
// =========================
static void tarOctal(char* out, size_t outLen, uint32_t val) {
  // tar numeric fields are octal, NUL or space terminated
  // ensure fixed width with leading zeros
  snprintf(out, outLen, "%0*o", (int)(outLen - 1), (unsigned)val);
}

static void tarChecksum(char* header) {
  // checksum field treated as spaces while computing
  memset(header + 148, ' ', 8);
  uint32_t sum = 0;
  for (int i = 0; i < 512; i++) sum += (uint8_t)header[i];
  // write checksum as octal, then NUL + space
  snprintf(header + 148, 8, "%06o", (unsigned)sum);
  header[154] = '\0';
  header[155] = ' ';
}

// Write one tar header into dst, which must have 512 bytes.
// The archive is built in PSRAM and sent in one call: chunked sending stalls on
// this board and leaves a truncated download behind.
static void tarBuildHeader(uint8_t* dst, const char* name, uint32_t size, char typeflag) {
  char* h = (char*)dst;
  memset(h, 0, 512);

  // name (100)
  strncpy(h, name, 100);

  // mode, uid, gid
  strncpy(h + 100, "0000777", 7);
  strncpy(h + 108, "0000000", 7);
  strncpy(h + 116, "0000000", 7);

  // size (12), mtime (12)
  tarOctal(h + 124, 12, size);
  tarOctal(h + 136, 12, (uint32_t)time(NULL));

  // typeflag
  h[156] = typeflag;

  // magic + version
  memcpy(h + 257, "ustar", 5);
  memcpy(h + 263, "00", 2);

  tarChecksum(h);
}

// An archive is built in PSRAM before it is sent, so it has to fit there. 8 MB
// is about 20 minutes of frames at the defaults.
#define TAR_MAX_BYTES (8u * 1024u * 1024u)

// Size of the archive for one clip folder: a 512-byte header plus the padded
// data of every file, and the two zero blocks that close a tar.
static bool tarClipSize(const char* clipDir, uint64_t* bytes) {
  uint64_t total = 1024;
  int files = 0;
  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) != pdTRUE) return false;
  File dir = SD.open(clipDir);
  if (!dir || !dir.isDirectory()) {
    if (dir) dir.close();
    xSemaphoreGive(g_sd_mutex);
    return false;
  }
  File e;
  while ((e = dir.openNextFile())) {
    const bool isDir = e.isDirectory();
    const uint32_t sz = isDir ? 0 : (uint32_t)e.size();
    e.close();
    if (isDir) continue;
    total += 512 + ((uint64_t)(sz + 511u) & ~511ULL);
    files++;
  }
  dir.close();
  xSemaphoreGive(g_sd_mutex);
  *bytes = total;
  return files > 0;
}

// Copy one clip folder into out as a tar. Returns the bytes written, or 0 when
// a file could not be read or the buffer was too small. The card lock is held
// for one file at a time, so the recorder keeps going during the copy.
static size_t tarBuildClip(const char* clipDir, uint8_t* out, size_t cap) {
  size_t used = 0;
  bool failed = false;      // a short archive must not be sent at all
  const char* dirName = (clipDir[0] == '/') ? clipDir + 1 : clipDir;

  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) != pdTRUE) return 0;
  File dir = SD.open(clipDir);
  const bool isDir = dir && dir.isDirectory();
  if (!isDir && dir) dir.close();
  xSemaphoreGive(g_sd_mutex);
  if (!isDir) return 0;

  while (true) {
    if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) != pdTRUE) break;
    File e = dir.openNextFile();
    const bool have = (bool)e;
    const bool entryIsDir = have ? e.isDirectory() : false;
    const uint32_t sz = (have && !entryIsDir) ? (uint32_t)e.size() : 0;
    String nm = have ? e.name() : String();
    if (have) e.close();
    xSemaphoreGive(g_sd_mutex);
    if (!have) break;
    if (entryIsDir) continue;

    const size_t padded = ((size_t)sz + 511u) & ~(size_t)511u;
    if (used + 512 + padded + 1024 > cap) {
      Serial.println("[sd] tar buffer too small");
      failed = true;
      break;
    }

    // Entry name inside the archive, e.g. "rec_000/frame_000001.jpg".
    char tarName[64];
    snprintf(tarName, sizeof(tarName), "%s/%s", dirName, nm.c_str());
    tarBuildHeader(out + used, tarName, sz, '0');
    used += 512;

    char path[80];
    snprintf(path, sizeof(path), "%s/%s", clipDir, nm.c_str());
    bool copied = false;
    if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
      File f = SD.open(path, FILE_READ);
      const bool opened = (bool)f;
      size_t got = 0;
      if (opened) {
        while (got < sz) {
          int n = f.read(out + used + got, sz - got);
          if (n <= 0) break;
          got += (size_t)n;
        }
        f.close();
        copied = (got == sz);
      }
      xSemaphoreGive(g_sd_mutex);
    }
    if (!copied) {
      Serial.printf("[sd] tar could not read %s\n", path);
      failed = true;
      break;
    }

    memset(out + used + sz, 0, padded - sz);   // tar data is padded to 512
    used += padded;
  }

  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
    dir.close();
    xSemaphoreGive(g_sd_mutex);
  }

  if (used == 0 || failed) return 0;
  memset(out + used, 0, 1024);                 // two zero blocks end the tar
  return used + 1024;
}

// =========================
// Sensor tuning
// =========================
static inline long clampLong(long v, long lo, long hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

// Push the whole tuning block into the sensor. Not every setter is implemented
// on every sensor (they return non-zero when unsupported); that is not fatal,
// so failures are deliberately ignored rather than aborting the restore.
static void applySensorSettings(sensor_t* s) {
  if (!s) return;
  s->set_brightness(s, g_sensor.brightness);
  s->set_contrast(s, g_sensor.contrast);
  s->set_saturation(s, g_sensor.saturation);
  s->set_sharpness(s, g_sensor.sharpness);
  s->set_denoise(s, g_sensor.denoise);
  s->set_ae_level(s, g_sensor.ae_level);
  s->set_special_effect(s, g_sensor.special_effect);
  s->set_wb_mode(s, g_sensor.wb_mode);
  s->set_gainceiling(s, (gainceiling_t)g_sensor.gainceiling);
  s->set_agc_gain(s, g_sensor.agc_gain);
  s->set_aec_value(s, g_sensor.ae_value);
  s->set_whitebal(s, g_sensor.awb ? 1 : 0);
  s->set_awb_gain(s, g_sensor.awb_gain ? 1 : 0);
  s->set_exposure_ctrl(s, g_sensor.aec ? 1 : 0);
  s->set_aec2(s, g_sensor.aec2 ? 1 : 0);
  s->set_gain_ctrl(s, g_sensor.agc ? 1 : 0);
  s->set_bpc(s, g_sensor.bpc ? 1 : 0);
  s->set_wpc(s, g_sensor.wpc ? 1 : 0);
  s->set_raw_gma(s, g_sensor.raw_gma ? 1 : 0);
  s->set_lenc(s, g_sensor.lenc ? 1 : 0);
  s->set_dcw(s, g_sensor.dcw ? 1 : 0);
  s->set_hmirror(s, g_sensor.hmirror ? 1 : 0);
  s->set_vflip(s, g_sensor.vflip ? 1 : 0);
  s->set_colorbar(s, g_sensor.colorbar ? 1 : 0);
}

// Return the sensor to the user-selected JPEG mode and re-apply tuning.
// Caller must hold g_cam_mutex.
static void restoreJpegModeLocked() {
  sensor_t* s = esp_camera_sensor_get();
  if (!s) return;
  s->set_framesize(s, CAMERA_FRAMESIZE_OPTIONS[g_resolutionIndex]);
  s->set_pixformat(s, PIXFORMAT_JPEG);
  s->set_quality(s, CAMERA_QUALITY_OPTIONS[g_qualityIndex]);
  applySensorSettings(s);
}

// Set one tuning value by name. Returns false when the name is unknown so the
// caller can answer 400 instead of silently pretending it worked.
// framesize/quality are indices into the option arrays, matching the UI.
static bool setSensorVar(const char* var, long val) {
  SensorSettings& c = g_sensor;

  if (!strcmp(var, "framesize")) {
    g_resolutionIndex = (uint8_t)clampLong(val, 0, (long)sensorMaxResIndex());
    return true;
  }
  if (!strcmp(var, "quality")) {
    g_qualityIndex = (uint8_t)clampLong(val, 0, 8);
    return true;
  }

  if      (!strcmp(var, "brightness"))     c.brightness     = (int8_t)clampLong(val, -2, 2);
  else if (!strcmp(var, "contrast"))       c.contrast       = (int8_t)clampLong(val, -2, 2);
  else if (!strcmp(var, "saturation"))     c.saturation     = (int8_t)clampLong(val, -2, 2);
  else if (!strcmp(var, "sharpness"))      c.sharpness      = (int8_t)clampLong(val, -3, 3);
  else if (!strcmp(var, "denoise"))        c.denoise        = (int8_t)clampLong(val, 0, 8);
  else if (!strcmp(var, "ae_level"))       c.ae_level       = (int8_t)clampLong(val, -2, 2);
  else if (!strcmp(var, "special_effect")) c.special_effect = (uint8_t)clampLong(val, 0, 6);
  else if (!strcmp(var, "wb_mode"))        c.wb_mode        = (uint8_t)clampLong(val, 0, 4);
  else if (!strcmp(var, "gainceiling"))    c.gainceiling    = (uint8_t)clampLong(val, 0, 6);
  else if (!strcmp(var, "agc_gain"))       c.agc_gain       = (uint8_t)clampLong(val, 0, 30);
  else if (!strcmp(var, "ae_value"))       c.ae_value       = (int16_t)clampLong(val, 0, 1200);
  else if (!strcmp(var, "awb"))            c.awb            = (val != 0);
  else if (!strcmp(var, "awb_gain"))       c.awb_gain       = (val != 0);
  else if (!strcmp(var, "aec"))            c.aec            = (val != 0);
  else if (!strcmp(var, "aec2"))           c.aec2           = (val != 0);
  else if (!strcmp(var, "agc"))            c.agc            = (val != 0);
  else if (!strcmp(var, "bpc"))            c.bpc            = (val != 0);
  else if (!strcmp(var, "wpc"))            c.wpc            = (val != 0);
  else if (!strcmp(var, "raw_gma"))        c.raw_gma        = (val != 0);
  else if (!strcmp(var, "lenc"))           c.lenc           = (val != 0);
  else if (!strcmp(var, "dcw"))            c.dcw            = (val != 0);
  else if (!strcmp(var, "hmirror"))        c.hmirror        = (val != 0);
  else if (!strcmp(var, "vflip"))          c.vflip          = (val != 0);
  else if (!strcmp(var, "colorbar"))       c.colorbar       = (val != 0);
  else return false;

  return true;
}

// =========================
// Motion detection
// =========================
static bool setCameraMode(pixformat_t fmt, framesize_t fs, int quality) {
  sensor_t* s = esp_camera_sensor_get();
  if (!s) return false;

  if (s->set_framesize(s, fs) != 0) return false;
  if (s->set_pixformat(s, fmt) != 0) return false;

  if (fmt == PIXFORMAT_JPEG) {
    s->set_quality(s, quality);
  }

  // allow sensor settle
  delay(10);
  return true;
}

static bool motionCheckAndUpdate(uint32_t nowMs) {
  // Switch to grayscale small frame. Lock the camera mutex so the stream
  // handler / recording cannot grab a frame while the sensor is being
  // reconfigured (which would corrupt stream frames).
  if (xSemaphoreTake(g_cam_mutex, portMAX_DELAY) != pdTRUE) return false;

  sensor_t* s = esp_camera_sensor_get();
  if (!s) {
    xSemaphoreGive(g_cam_mutex);
    return false;
  }

  if (s->set_framesize(s, MOTION_FRAMESIZE) != 0) {
    xSemaphoreGive(g_cam_mutex);
    return false;
  }
  if (s->set_pixformat(s, PIXFORMAT_GRAYSCALE) != 0) {
    xSemaphoreGive(g_cam_mutex);
    return false;
  }
  // Release lock while the sensor settles (delay blocks the task). 40 ms,
  // not 10 ms: 10 ms after a format change the OV3660 can still hand back a
  // half-settled frame, and a half-settled frame diffs like movement.
  xSemaphoreGive(g_cam_mutex);
  delay(40);

  // Grab a grayscale frame while holding the lock (no concurrent grab).
  // The first frame after a format change is thrown away: the sensor is
  // still settling and the driver can hand back a stale or half-built
  // frame, which diffed against the last good frame looks exactly like
  // movement. That stale frame is what made motion fire again and again
  // with nobody in the room. One throwaway frame after every switch
  // removes that error.
  if (xSemaphoreTake(g_cam_mutex, portMAX_DELAY) != pdTRUE) return false;
  camera_fb_t* stale = esp_camera_fb_get();
  if (stale) esp_camera_fb_return(stale);
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    // Restore JPEG mode and release
    restoreJpegModeLocked();
    xSemaphoreGive(g_cam_mutex);
    delay(10);
    return false;
  }

  bool motion = false;

  if (fb->format == PIXFORMAT_GRAYSCALE && fb->len > 0) {
    if (!g_prevGray) {
      g_prevGray = (uint8_t*)ps_malloc(fb->len);
      if (g_prevGray) {
        memcpy(g_prevGray, fb->buf, fb->len);
        g_prevGrayLen = fb->len;
      }
    } else if (g_prevGrayLen == fb->len) {
      // Sample every 2 bytes to reduce CPU (still works). Count the pixels
      // that changed a lot as well as the average change; the verdict below
      // needs both (see MOTION_CHANGED_DELTA).
      uint32_t sad = 0;
      uint32_t changed = 0;
      const uint8_t* cur2 = fb->buf;
      const uint8_t* prev = g_prevGray;

      for (size_t i = 0; i < fb->len; i += 2) {
        int d = (int)cur2[i] - (int)prev[i];
        if (d < 0) d = -d;
        sad += (uint32_t)d;
        if (d >= MOTION_CHANGED_DELTA) changed++;
      }

      uint32_t samples = (uint32_t)(fb->len / 2);
      uint32_t meanDiff = (samples > 0) ? (sad / samples) : 0;
      // Changed share, as a whole percent, kept for the debug line below.
      // It is the same share the gate tests (changed*100 >= samples*PCT);
      // computing it as a percent here only rounds it for printing.
      const uint32_t changedPct = (samples > 0) ? (changed * 100u / samples) : 0;

      if (meanDiff >= MOTION_THRESHOLD &&
          samples > 0 && (uint64_t)changed * 100 >= (uint64_t)samples * MOTION_CHANGED_PCT) {
        motion = true;
        // Diagnostics, printed only when the mean gate passes so quiet
        // frames do not flood the serial log. Shows why a check counted as
        // motion: how far the picture moved on average, what share of
        // sampled pixels jumped, and where the streak/quiet-start state
        // stood when the verdict was made (streak is updated below, so the
        // value printed here is the count before this frame).
        Serial.printf("[motion] mean=%u changed=%u/%% streak=%u quiet=%u\n",
                      (unsigned)meanDiff, (unsigned)changedPct,
                      (unsigned)g_motionStreak, (unsigned)g_motionQuietChecks);
      }

      // The baseline becomes this frame, in full. The old quarter-blend
      // updated only every second byte, so the other half of the baseline
      // stayed at the very first frame forever and kept arguing with the
      // sensor; a steady light change also took many checks to absorb and
      // fired motion the whole time. Taking the whole frame as the new
      // baseline absorbs a light step in one check.
      memcpy(g_prevGray, cur2, fb->len);
    } else {
      // length mismatch: re-init
      free(g_prevGray);
      g_prevGray = (uint8_t*)ps_malloc(fb->len);
      if (g_prevGray) {
        memcpy(g_prevGray, fb->buf, fb->len);
        g_prevGrayLen = fb->len;
      }
    }
  }

  esp_camera_fb_return(fb);
  xSemaphoreGive(g_cam_mutex);

  // Restore normal JPEG mode, including the user's resolution, quality and
  // image tuning — a pixformat change resets the sensor registers.
  if (xSemaphoreTake(g_cam_mutex, portMAX_DELAY) == pdTRUE) {
    restoreJpegModeLocked();
    xSemaphoreGive(g_cam_mutex);
    delay(10);
  }

  // One odd check must not start recording (a frame that slipped through
  // despite the discard above, a light flicker). Motion counts only after
  // MOTION_STREAK_NEEDED qualifying checks in a row; a real hand stays for
  // seconds, so it passes easily. Any quiet check resets the streak, and a
  // quiet check also ends a recording through the POST_MOTION_MS window
  // expiring on its own.
  //
  // Quiet-start rule on top of the streak: a NEW window may only open when
  // the scene had been quiet for MOTION_QUIET_START_CHECKS checks before
  // the motion started. The quiet count is built up only by non-motion
  // checks (capped, so it cannot overflow) and is spent by the first
  // qualifying motion frame. While no window is open and the quiet run is
  // too short, the streak is held at 0, so noisy frames at boot or after a
  // light step cannot carry a streak into a recording. Once a window has
  // opened (g_motionWindowOpen), further motion frames keep refreshing
  // g_motionActiveUntil directly, with no new quiet run needed; the window
  // closes on the first non-motion frame, after which a fresh quiet run
  // must be earned again. The POST_MOTION_MS hold in the main loop still
  // applies on top of g_motionActiveUntil, unchanged.
  if (motion) {
    if (g_motionWindowOpen || g_motionQuietChecks >= MOTION_QUIET_START_CHECKS) {
      // Window already open, or the quiet-start run was earned: this frame
      // may count toward the streak and (once the streak is long enough)
      // open/refresh the window.
      g_motionQuietChecks = 0;  // spent by the first qualifying frame
      if (++g_motionStreak >= MOTION_STREAK_NEEDED) {
        g_motionActiveUntil = nowMs + POST_MOTION_MS;
        g_motionWindowOpen = true;
      }
    } else {
      // Too soon after boot / a light step: spend the short quiet run and
      // hold the streak at 0 so this burst cannot become a recording.
      g_motionQuietChecks = 0;
      g_motionStreak = 0;
    }
  } else {
    g_motionStreak = 0;
    g_motionWindowOpen = false;  // first quiet frame closes the window
    if (g_motionQuietChecks < MOTION_QUIET_START_CHECKS) {
      g_motionQuietChecks++;  // capped at the quiet-start requirement
    }
  }

  return motion;
}

// =========================
// Web UI (HTML)
// =========================
// The UI is a small site, not one long page: a home screen with tiles, and one
// page per job (live view, camera settings, image tuning, capture, audio,
// tools, Wi-Fi, Bluetooth, clips). Every page shares the CSS and the small helper script
// below, and every page except the home screen has a back arrow to "/".
//
// Pages are sent in chunks so the whole document never has to sit in one
// String on the heap.

static const char PAGE_HEAD[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="theme-color" content="#0a0c10">
<title>XiaoCam</title>
<style>
  :root{--bg:#0a0c10;--panel:#11161f;--panel2:#0c1118;--line:#1e2634;
    --ink:#e7ecf3;--dim:#8b96a8;--amber:#f0a822;--live:#25c06a;--rec:#e5484d;--r:12px}
  *{box-sizing:border-box}
  html,body{margin:0}
  body{background:var(--bg);color:var(--ink);
    font:15px/1.5 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,Arial,sans-serif;
    -webkit-text-size-adjust:100%}
  .wrap{max-width:880px;margin:0 auto;padding:14px 16px 40px}

  .bar{display:flex;align-items:center;gap:12px;padding:2px 0 14px}
  .bar h1{font-size:17px;margin:0;font-weight:600;letter-spacing:.02em}
  .spacer{flex:1}
  .back{display:inline-flex;align-items:center;justify-content:center;width:38px;height:38px;
    border-radius:10px;border:1px solid var(--line);background:var(--panel);color:var(--ink);
    text-decoration:none;font-size:18px;line-height:1;flex:0 0 auto}
  .back:hover{border-color:#2c3a4f;background:#141b26}
  .back:focus-visible{outline:2px solid var(--amber);outline-offset:2px}
  .brand{width:22px;height:22px;border-radius:50%;border:2px solid var(--amber);position:relative;flex:0 0 auto}
  .brand::after{content:"";position:absolute;inset:5px;border-radius:50%;background:var(--amber)}

  .state{display:inline-flex;align-items:center;gap:7px;font-size:12px;letter-spacing:.08em;
    text-transform:uppercase;color:var(--dim);border:1px solid var(--line);border-radius:999px;padding:5px 11px}
  .state i{width:8px;height:8px;border-radius:50%;background:var(--dim);display:block}
  .state.live{color:var(--live);border-color:rgba(37,192,106,.4)}
  .state.live i{background:var(--live);box-shadow:0 0 0 3px rgba(37,192,106,.18)}
  .state.rec{color:var(--rec);border-color:rgba(229,72,77,.45)}
  .state.rec i{background:var(--rec);animation:blink 1.4s steps(2,end) infinite}
  @keyframes blink{50%{opacity:.25}}

  .panel{background:var(--panel);border:1px solid var(--line);border-radius:var(--r);padding:14px;margin:0 0 14px}
  .panel h2{font-size:12px;letter-spacing:.1em;text-transform:uppercase;color:var(--dim);
    margin:0 0 10px;font-weight:600}
  .panel h2 span{color:var(--amber);text-transform:none;letter-spacing:0;font-weight:500}
  p.sub{color:var(--dim);font-size:13px;margin:0 0 10px}

  .tiles{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:10px}
  .tile{display:flex;flex-direction:column;gap:6px;padding:14px;border:1px solid var(--line);
    border-radius:12px;background:var(--panel);color:var(--ink);text-decoration:none;min-height:110px}
  .tile:hover{border-color:#33425a;background:#141b26}
  .tile:focus-visible{outline:2px solid var(--amber);outline-offset:2px}
  .tile svg{width:22px;height:22px;stroke:var(--amber);fill:none;stroke-width:1.7;stroke-linecap:round;stroke-linejoin:round}
  .tile b{font-size:15px;font-weight:600}
  .tile em{font-style:normal;font-size:12px;color:var(--dim);line-height:1.4}

  .view{position:relative;background:#000;border-radius:var(--r);overflow:hidden;border:1px solid var(--line)}
  #stream{display:block;width:100%;aspect-ratio:4/3;max-height:56vh;object-fit:contain;background:#000}
  .corners::before,.corners::after{content:"";position:absolute;width:18px;height:18px;
    border:2px solid rgba(240,168,34,.75);pointer-events:none}
  .corners::before{top:8px;left:8px;border-right:0;border-bottom:0}
  .corners::after{bottom:8px;right:8px;border-left:0;border-top:0}
  #st{position:absolute;left:8px;bottom:8px;right:8px;font:11px/1.4 ui-monospace,Menlo,monospace;
    background:rgba(0,0,0,.62);color:#dfe6ef;padding:4px 7px;border-radius:6px;
    overflow:hidden;text-overflow:ellipsis;white-space:nowrap}

  .stats{display:grid;grid-template-columns:repeat(4,1fr);gap:1px;background:var(--line);
    border:1px solid var(--line);border-radius:10px;overflow:hidden;margin-top:10px}
  .stats div{background:var(--panel2);padding:8px 10px}
  .stats b{display:block;font-size:15px;font-weight:600}
  .stats span{font-size:10px;letter-spacing:.06em;text-transform:uppercase;color:var(--dim)}

  .netline{display:flex;flex-wrap:wrap;gap:12px;align-items:center;margin-top:10px;
    padding-top:10px;border-top:1px solid var(--line);font-size:13px;color:var(--dim)}

  .notice{display:none;margin-top:10px;border:1px solid rgba(240,168,34,.35);
    background:rgba(240,168,34,.08);color:#f4c877;border-radius:10px;padding:9px 11px;font-size:13px}
  .notice.on{display:block}

  .bar-buttons{display:grid;grid-template-columns:repeat(auto-fit,minmax(126px,1fr));gap:8px;margin-top:12px}
  button,.btnlink{min-height:44px;background:#182231;color:var(--ink);border:1px solid var(--line);
    border-radius:10px;font:inherit;font-size:14px;font-weight:500;cursor:pointer;padding:0 12px;
    transition:background .12s ease,border-color .12s ease;display:inline-flex;
    align-items:center;justify-content:center;text-decoration:none}
  button:hover,.btnlink:hover{background:#1f2b3d;border-color:#2c3a4f}
  button:active{transform:translateY(1px)}
  button:focus-visible,.btnlink:focus-visible{outline:2px solid var(--amber);outline-offset:2px}
  button.primary{background:var(--amber);border-color:var(--amber);color:#1a1204;font-weight:600}
  button.primary:hover{background:#ffb733}
  button.ghost{background:transparent}

  label{display:block;font-size:11px;letter-spacing:.07em;text-transform:uppercase;color:var(--dim);margin:0 0 5px}
  select,input,textarea{width:100%;min-height:40px;background:var(--panel2);color:var(--ink);
    border:1px solid var(--line);border-radius:9px;padding:8px 10px;font:inherit;font-size:14px}
  textarea{min-height:104px;font:12px/1.4 ui-monospace,Menlo,monospace;resize:vertical}
  select:focus-visible,input:focus-visible,textarea:focus-visible{outline:2px solid var(--amber);outline-offset:1px}
  .fields{display:grid;grid-template-columns:repeat(auto-fit,minmax(190px,1fr));gap:12px}
  .checks{display:grid;grid-template-columns:repeat(auto-fit,minmax(180px,1fr));gap:8px;margin-top:14px}
  .checks label{display:flex;align-items:center;gap:9px;margin:0;text-transform:none;letter-spacing:0;
    font-size:14px;color:var(--ink);min-height:36px;cursor:pointer}
  .checks input{width:18px;height:18px;accent-color:var(--amber);flex:0 0 auto;min-height:0}

  .slider{margin-top:12px}
  .slider .head{display:flex;justify-content:space-between;align-items:baseline}
  .slider .head label{margin:0}
  .slider .head output{font:12px ui-monospace,Menlo,monospace;color:var(--amber)}
  input[type=range]{width:100%;margin:6px 0 0;accent-color:var(--amber);min-height:0;padding:0;background:none;border:0}

  .grid2{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-top:10px}
  .grid2 label{display:block;margin-bottom:4px}
  .row select{max-width:54%;min-height:38px;background:#101722;color:var(--ink);
    border:1px solid var(--line);border-radius:8px;font:inherit;font-size:12px;padding:0 6px}
  .list{display:flex;flex-direction:column;gap:6px}
  .row{display:flex;justify-content:space-between;align-items:center;gap:10px;padding:11px 12px;
    border:1px solid var(--line);border-radius:10px;background:var(--panel2);font-size:15px;min-height:48px}
  .row button{min-height:36px;flex:0 0 auto;padding:0 12px;font-size:13px}
  .row .weak{color:var(--dim);font-size:12px;white-space:nowrap}

  table{width:100%;border-collapse:collapse;font-size:13px}
  th,td{text-align:left;padding:8px 6px;border-bottom:1px solid var(--line)}
  th{color:var(--dim);font-weight:500;font-size:11px;letter-spacing:.06em;text-transform:uppercase}
  code{font:12px ui-monospace,Menlo,monospace;color:var(--amber)}

  #msg,.msgline{min-height:22px;font-size:14px;margin:12px 2px 0}
  #msg.ok,.msgline.ok{color:#59d68f}
  #msg.err,.msgline.err{color:#ff9a9d}
  .links{display:flex;flex-wrap:wrap;gap:16px;font-size:13px;color:var(--dim);margin:18px 2px 0}
  .links a{color:var(--amber);text-decoration:none}
  .links a:hover{text-decoration:underline}

  @media(max-width:420px){
    .stats{grid-template-columns:repeat(2,1fr)}
    .bar-buttons{grid-template-columns:1fr 1fr}
    .bar-buttons .wide{grid-column:1 / -1}
  }
</style>
</head>
<body>
<script>
(function(){
  "use strict";
  // Shared helpers. Defined before any page content so the page scripts can
  // use XC right away. The status poller starts from the footer script, once
  // the pill element exists.
  const api = async function(path, opts){
    const r = await fetch(path, Object.assign({credentials:"same-origin"}, opts || {}));
    if (!r.ok) throw new Error(r.status === 401 ? "Login required. Reload the page." : "HTTP " + r.status);
    return r;
  };
  const $ = function(id){ return document.getElementById(id); };
  const setPill = function(kind, label){
    const p = $("pill"); if (!p) return;
    p.className = "state " + kind;
    $("pilltxt").textContent = label;
  };
  const status = async function(){
    const j = await (await api("/status")).json();
    setPill(j.recording ? "rec" : "live", j.recording ? "Recording" : (j.apMode ? "Access point" : "Live"));
    return j;
  };
  window.XC = {
    api: api, $: $, setPill: setPill, status: status,
    msg: function(text, cls){ const m = $("msg"); if (m) { m.className = cls || ""; m.textContent = text; } }
  };
})();
</script>
)rawliteral";

static const char PAGE_FOOT[] PROGMEM = R"rawliteral(
<nav class="links">
  <a href="/" title="Back to the main page">Home</a>
  <a href="/live" title="Live view">Live</a>
  <a href="/clips" title="Clips on the SD card">Clips</a>
  <a href="/sound" title="Record sound">Audio</a>
  <a href="/tools" title="Scans, PIN check, USB keyboard">Tools</a>
  <a href="/hardware" title="Battery, buttons and I2C">Hardware</a>
  <a href="/wifi" title="Wi-Fi and login">Wi-Fi</a>
  <span title="XiaoCam">XiaoCam</span>
</nav>
</div>
<script>
(function(){
  "use strict";
  if (!window.XC || !XC.$("pill")) return;
  const tick = function(){ XC.status().catch(function(){ XC.setPill("off", "Offline"); }); };
  tick(); setInterval(tick, 3000);
})();
</script>
)rawliteral";

// ---------------------------------------------------------------------------
// Building a page in PSRAM, then sending it with one Content-Length write.
//
// The pages were sent with chunked encoding (httpd_resp_sendstr_chunk). On this
// board that response never arrives: the phone receives the 200 status line and
// nothing else, which is the blank white page seen in Safari on an iPhone, and
// the web server task stays blocked so every later request times out too. A
// plain httpd_resp_send with a Content-Length works (that is how /status and
// /sensor answer), so pages are now assembled first and sent in one piece.
//
// The pieces are collected in PSRAM, of which the board has 8 MB free, instead
// of internal RAM, of which it has a few KB. The buffer is kept between pages
// and grows only when a page needs more room.
// ---------------------------------------------------------------------------
static char  *g_page      = nullptr;  // page text, allocated in PSRAM
static size_t g_pageLen   = 0;        // bytes used by the page being built
static size_t g_pageCap   = 0;        // bytes allocated

// Append bytes to the page under construction.
static void pageAdd(const char *data, size_t len) {
  if (!data || len == 0) return;
  if (g_pageLen + len > g_pageCap) {
    size_t want = g_pageCap ? g_pageCap : 16384;
    while (want < g_pageLen + len) want *= 2;
    if (want > 65536) {   // a page bigger than this is a bug, not a big page
      Serial.printf("[http] page too large (%u bytes)\n", (unsigned)(g_pageLen + len));
      return;
    }
    char *grown = (char *)ps_realloc(g_page, want);
    if (!grown) {
      Serial.printf("[http] page buffer full at %u bytes\n", (unsigned)g_pageLen);
      return;
    }
    g_page = grown;
    g_pageCap = want;
  }
  memcpy(g_page + g_pageLen, data, len);
  g_pageLen += len;
}

// Same, for a NUL-terminated string.
static void pageAddStr(const char *text) {
  if (text) pageAdd(text, strlen(text));
}

// Start a page: shared head, then its title bar. The home page shows the brand;
// every other page shows a back arrow to "/".
static void pageBegin(httpd_req_t *req, const char *title, bool showBack) {
  g_pageLen = 0;                     // reuse the buffer for this page
  httpd_resp_set_type(req, "text/html");
  pageAddStr(PAGE_HEAD);
  char bar[320];
  if (showBack) {
    snprintf(bar, sizeof(bar),
             "<div class=\"wrap\"><header class=\"bar\">"
             "<a class=\"back\" href=\"/\" title=\"Back to the main page\" aria-label=\"Back to the main page\">&larr;</a>"
             "<h1>%s</h1><span class=\"spacer\"></span>"
             "<span class=\"state\" id=\"pill\"><i></i><span id=\"pilltxt\">Connecting</span></span>"
             "</header>", title);
  } else {
    snprintf(bar, sizeof(bar),
             "<div class=\"wrap\"><header class=\"bar\">"
             "<span class=\"brand\" aria-hidden=\"true\"></span><h1>%s</h1><span class=\"spacer\"></span>"
             "<span class=\"state\" id=\"pill\"><i></i><span id=\"pilltxt\">Connecting</span></span>"
             "</header>", title);
  }
  pageAddStr(bar);
}

// Finish a page: optional page script, shared footer, then one write with a
// Content-Length so the phone knows exactly how much to expect.
static esp_err_t pageEnd(httpd_req_t *req, const char *script) {
  if (script && script[0]) pageAddStr(script);
  pageAddStr(PAGE_FOOT);

  if (!g_page || g_pageLen == 0) {
    Serial.printf("[http] %s page buffer empty; sending 500\n", req->uri);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Page build failed");
    return ESP_FAIL;
  }

  esp_err_t err = httpd_resp_send(req, g_page, g_pageLen);
  if (err != ESP_OK) {
    Serial.printf("[http] %s send of %u bytes failed: 0x%x heap=%u\n",
                  req->uri, (unsigned)g_pageLen, err, (unsigned)ESP.getFreeHeap());
  }
  g_pageLen = 0;   // buffer stays allocated for the next page
  return err;
}

// ---------------------------------------------------------------------------
// Home: status summary and the tiles that lead to each page.
// ---------------------------------------------------------------------------
static esp_err_t index_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "XiaoCam", false);

  pageAddStr(R"html(<section class="panel">
    <div class="stats">
      <div><b id="st_rec">--</b><span>Recording</span></div>
      <div><b id="st_motion">--</b><span>Motion</span></div>
      <div><b id="st_frames">--</b><span>Frames</span></div>
      <div><b id="st_sd">--</b><span>SD Card</span></div>
    </div>
    <div class="netline"><span id="netmode">--</span><span id="netaddr">--</span></div>
  </section>
  <section class="panel">
    <h2>Go to</h2>
    <div class="tiles">
      <a class="tile" href="/live" title="Watch the camera and record">
        <svg viewBox="0 0 24 24"><path d="M9 6l10 6-10 6z"/></svg>
        <b>Live view</b><em>Watch, record, protect a clip</em></a>
      <a class="tile" href="/camera" title="Resolution, quality, motion and clip length">
        <svg viewBox="0 0 24 24"><rect x="3" y="7" width="18" height="13" rx="3"/><circle cx="12" cy="13.5" r="3.4"/></svg>
        <b>Camera</b><em>Resolution and recording</em></a>
      <a class="tile" href="/tuning" title="Brightness, contrast and the rest of the image controls">
        <svg viewBox="0 0 24 24"><path d="M4 7h16M4 12h16M4 17h16"/><circle cx="9" cy="7" r="2"/><circle cx="15" cy="12" r="2"/><circle cx="8" cy="17" r="2"/></svg>
        <b>Image tuning</b><em>Brightness, contrast, colour</em></a>
      <a class="tile" href="/still" title="Save one picture">
        <svg viewBox="0 0 24 24"><rect x="3" y="4" width="18" height="16" rx="3"/><circle cx="9" cy="9" r="2"/><path d="M5 18l5-5 4 4 3-3 3 3"/></svg>
        <b>Capture</b><em>Save one still picture</em></a>
      <a class="tile" href="/sound" title="Record sound only, no picture">
        <svg viewBox="0 0 24 24"><rect x="9" y="3" width="6" height="11" rx="3"/><path d="M5 11a7 7 0 0014 0M12 18v3M8 21h8"/></svg>
        <b>Audio</b><em>Record sound only</em></a>
      <a class="tile" href="/tools" title="Wi-Fi scan, Bluetooth scan, PIN check, USB keyboard">
        <svg viewBox="0 0 24 24"><path d="M14.5 5.5a3.5 3.5 0 014.9 4.9L8 21.8 3 22l.2-5L14.5 5.5z"/><path d="M13 7l4 4"/></svg>
        <b>Tools</b><em>Scans, PIN check, typing</em></a>
      <a class="tile" href="/hardware" title="Battery level, buttons and touch pads, I2C scan">
        <svg viewBox="0 0 24 24"><rect x="2" y="8" width="17" height="8" rx="2"/><path d="M22 11v2"/><path d="M6 12h6"/></svg>
        <b>Hardware</b><em>Battery, buttons, I2C</em></a>
      <a class="tile" href="/wifi" title="Join a network and set the login">
        <svg viewBox="0 0 24 24"><path d="M4 9a13 13 0 0116 0M7 13a9 9 0 0110 0M10 17a4 4 0 014 0"/><circle cx="12" cy="20" r="1"/></svg>
        <b>Wi-Fi</b><em>Network, login, HTTPS</em></a>
      <a class="tile" href="/bluetooth" title="Bluetooth radio and service">
        <svg viewBox="0 0 24 24"><path d="M9 5v14l7-4-7-4 7-4"/></svg>
        <b>Bluetooth</b><em>BLE service and trigger</em></a>
      <a class="tile" href="/clips" title="Clips stored on the SD card">
        <svg viewBox="0 0 24 24"><rect x="3" y="5" width="18" height="14" rx="2"/><path d="M7 5v14M17 5v14M3 9h4M3 15h4M17 9h4M17 15h4"/></svg>
        <b>Clips</b><em>Browse and download</em></a>
    </div>
  </section>
  <div id="msg" role="status" aria-live="polite"></div>
)html");

  pageAddStr(R"html(<script>
(function(){
  "use strict";
  const $ = XC.$;
  function fill(j){
    $("st_rec").textContent = j.recording ? "REC" : "STBY";
    $("st_motion").textContent = j.motionEnabled ? "ON" : "OFF";
    $("st_frames").textContent = String(j.frames);
    $("st_sd").textContent = j.sdAvailable ? "OK" : "NONE";
    $("netmode").textContent = j.apMode ? "Access point" : "Wi-Fi";
    $("netaddr").textContent = (j.hostname || "xiaocam.local") + " · " +
      (j.apMode ? "192.168.4.1" : j.ip) + (j.apMode ? "" : " · " + j.rssi + " dBm");
  }
  const tick = function(){ XC.api("/status").then(function(r){ return r.json(); }).then(fill)
    .catch(function(){ XC.setPill("off", "Offline"); }); };
  tick(); setInterval(tick, 3000);
})();
</script>
)html");

  return pageEnd(req, NULL);
}

// ---------------------------------------------------------------------------
// Live view.
// ---------------------------------------------------------------------------
static esp_err_t live_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "Live view", true);

  pageAddStr(R"html(<section class="panel">
    <div class="view corners">
      <img id="stream" src="/stream" alt="Live camera view">
      <div id="st">Connecting…</div>
    </div>
    <div class="notice" id="sdbanner">No microSD card found. Live view and settings still work. Insert a FAT32 card and reboot to record clips.</div>
    <div class="stats">
      <div><b id="st_rec">--</b><span>Recording</span></div>
      <div><b id="st_motion">--</b><span>Motion</span></div>
      <div><b id="st_frames">--</b><span>Frames</span></div>
      <div><b id="st_sd">--</b><span>SD Card</span></div>
    </div>
    <div class="bar-buttons">
      <button class="primary" id="btnRec" onclick="rec()" title="Start or stop writing frames to the SD card">Record</button>
      <button onclick="protect()" title="Keep the current clip safe from overwrite">Protect clip</button>
      <button onclick="motion()" title="Turn motion-triggered recording on or off">Motion</button>
      <button onclick="snap()" title="Save one frame as a JPEG on this device">Snapshot</button>
      <a class="btnlink" href="/clips" title="Open the clip list">Clips</a>
      <button class="ghost" onclick="dl()" title="Download the current clip as a .tar file">Download clip</button>
    </div>
  </section>
  <div id="msg" role="status" aria-live="polite"></div>
)html");

  pageAddStr(R"html(<script>
(function(){
  "use strict";
  const $ = XC.$;
  function fill(j){
    $("st_rec").textContent = j.recording ? "REC" : "STBY";
    $("st_motion").textContent = j.motionEnabled ? "ON" : "OFF";
    $("st_frames").textContent = String(j.frames);
    $("st_sd").textContent = j.sdAvailable ? "OK" : "NONE";
    $("btnRec").textContent = j.recording ? "Stop recording" : "Record";
    $("sdbanner").className = "notice" + (j.sdAvailable ? "" : " on");
    $("st").textContent = "CLIP " + j.clipDir + (j.protected ? " LOCKED" : "") +
      "  FRAMES " + j.frames + "  THRESHOLD " + j.motionThreshold;
  }
  function tick(){
    XC.api("/status").then(function(r){ return r.json(); }).then(fill)
      .catch(function(){ $("st").textContent = "Camera not reachable. Check the connection, then reload."; });
  }
  window.rec = async function(){
    try{ await XC.api("/control?action=toggle"); tick(); XC.msg("Recording changed.", "ok"); }
    catch(e){ XC.msg(e.message, "err"); }
  };
  window.protect = async function(){
    if (!confirm("Keep the current clip safe from overwrite?")) return;
    try{ await XC.api("/control?action=protect"); tick(); XC.msg("Clip protected.", "ok"); }
    catch(e){ XC.msg(e.message, "err"); }
  };
  window.motion = async function(){
    try{ await XC.api("/control?action=motion_toggle"); tick(); XC.msg("Motion detection changed.", "ok"); }
    catch(e){ XC.msg(e.message, "err"); }
  };
  window.snap = async function(){
    XC.msg("Capturing…");
    try{
      const r = await XC.api("/capture?save=0");
      const blob = await r.blob();
      const url = URL.createObjectURL(blob);
      const a = document.createElement("a");
      a.href = url; a.download = "xiaocam_" + Date.now() + ".jpg";
      document.body.appendChild(a); a.click(); a.remove();
      setTimeout(function(){ URL.revokeObjectURL(url); }, 4000);
      XC.msg("Still saved (" + Math.round(blob.size / 1024) + " KB).", "ok");
    }catch(e){ XC.msg("Capture failed. " + e.message, "err"); }
  };
  window.dl = async function(){
    XC.msg("Preparing download…");
    try{
      const r = await XC.api("/download?clip=current");
      const blob = await r.blob();
      const url = URL.createObjectURL(blob);
      const a = document.createElement("a");
      a.href = url; a.download = "clip.tar";
      document.body.appendChild(a); a.click(); a.remove();
      setTimeout(function(){ URL.revokeObjectURL(url); }, 4000);
      XC.msg("Download started.", "ok");
    }catch(e){ XC.msg("Download failed. " + e.message, "err"); }
  };
  tick(); setInterval(tick, 2000);
})();
</script>
)html");

  return pageEnd(req, NULL);
}

// ---------------------------------------------------------------------------
// Camera settings.
// ---------------------------------------------------------------------------
static esp_err_t camera_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "Camera", true);

  pageAddStr(R"html(<section class="panel">
    <h2>Picture and recording <span id="sensorName"></span></h2>
    <div class="fields" id="appSettings"></div>
    <div class="checks" id="appToggles"></div>
    <div class="bar-buttons">
      <button class="primary" onclick="saveAppSettings()" title="Apply these settings and keep them after a reboot">Save settings</button>
    </div>
  </section>
  <div id="msg" role="status" aria-live="polite"></div>
)html");

  pageAddStr(R"html(<script>
(function(){
  "use strict";
  const $ = XC.$;
  const QUAL_OPTS = ["10 (best)","11","12","15","18","25","35","50","63 (smallest)"];
  const THRESH_OPTS = ["5 (most sensitive)","10","15","18","20","25","30","35","40 (least sensitive)"];
  const INTERVAL_OPTS = [10,20,50,100,200,500,1000,2000,5000];
  const FALLBACK_RES = ["QQVGA 160x120","HQVGA 240x176","QVGA 320x240","VGA 640x480",
    "SVGA 800x600","XGA 1024x768","HD 1280x720","SXGA 1280x1024","UXGA 1600x1200",
    "QXGA 2048x1536","FHD 1920x1080","QHD 2560x1440","QSXGA 2560x1920","5MP 2592x1944"];
  let current = {};

  const SELECTS = [
    {k:"resolutionIndex", label:"Resolution", title:"Frame size. Larger frames look better and use more SD space."},
    {k:"qualityIndex", label:"JPEG quality", opts:QUAL_OPTS, title:"Lower numbers look better and use more SD space."},
    {k:"motionThreshIndex", label:"Motion threshold", opts:THRESH_OPTS, title:"How much the picture must change before motion counts."},
    {k:"frameIntervalMs", label:"Frame interval", opts:INTERVAL_OPTS.map(function(v){return v+" ms";}), vals:INTERVAL_OPTS, title:"Time between frames written to the SD card."},
    {k:"clipSeconds", label:"Clip length", opts:["30 s","60 s","2 min","5 min"], vals:[30,60,120,300], title:"How long each clip folder runs before a new one starts."}
  ];
  const TOGGLES = [
    {k:"motionEnabled", label:"Motion detection", title:"Record only while something moves."},
    {k:"bleEnabled", label:"Bluetooth radio", title:"Turn BLE advertising on or off. Applies after a reboot."},
    {k:"snapshotSave", label:"Save stills to SD", title:"Keep a copy of every still on the SD card."}
  ];

  function render(){
    const res = (Array.isArray(current.resolutions) && current.resolutions.length) ? current.resolutions : FALLBACK_RES;
    $("appSettings").innerHTML = SELECTS.map(function(s){
      const opts = s.k === "resolutionIndex" ? res : s.opts;
      return '<div><label for="app_' + s.k + '">' + s.label + '</label>' +
        '<select id="app_' + s.k + '" title="' + s.title + '">' +
        opts.map(function(o,i){
          return '<option value="' + (s.vals ? s.vals[i] : i) + '">' + o + '</option>';
        }).join("") + "</select></div>";
    }).join("");
    $("appToggles").innerHTML = TOGGLES.map(function(t){
      return '<label title="' + t.title + '"><input type="checkbox" id="app_' + t.k + '"> ' + t.label + "</label>";
    }).join("");
  }

  function fill(){
    SELECTS.forEach(function(s){
      const el = $("app_" + s.k);
      if (el && current[s.k] !== undefined) el.value = String(current[s.k]);
    });
    TOGGLES.forEach(function(t){
      const el = $("app_" + t.k);
      if (el) el.checked = !!current[t.k];
    });
    $("sensorName").textContent = current.sensor ? "· " + current.sensor : "";
  }

  async function load(){
    try{
      current = await (await XC.api("/sensor")).json();
      render(); fill();
    }catch(e){ XC.msg("Could not read the settings. " + e.message, "err"); }
  }

  window.saveAppSettings = async function(){
    const parts = SELECTS.map(function(s){
      return s.k + "=" + encodeURIComponent($("app_" + s.k).value);
    }).concat(TOGGLES.map(function(t){
      return t.k + "=" + ($("app_" + t.k).checked ? 1 : 0);
    }));
    XC.msg("Saving…");
    try{
      await XC.api("/settings?" + parts.join("&"), {method:"POST"});
      await load();
      XC.msg("Settings saved. They stay after a reboot.", "ok");
    }catch(e){ XC.msg("Save failed. " + e.message, "err"); }
  };

  load();
})();
</script>
)html");

  return pageEnd(req, NULL);
}

// ---------------------------------------------------------------------------
// Image tuning.
// ---------------------------------------------------------------------------
static esp_err_t tuning_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "Image tuning", true);

  pageAddStr(R"html(<section class="panel">
    <h2>Picture controls</h2>
    <div id="tuneSliders"></div>
    <div class="checks" id="tuneToggles"></div>
    <div class="bar-buttons">
      <button onclick="resetTuning()" title="Set every image control back to its default">Reset tuning</button>
    </div>
  </section>
  <div id="msg" role="status" aria-live="polite"></div>
)html");

  pageAddStr(R"html(<script>
(function(){
  "use strict";
  const $ = XC.$;
  const SLIDERS = [
    ["brightness","Brightness",-2,2,1,"Lighten or darken the picture."],
    ["contrast","Contrast",-2,2,1,"Separate light and dark areas more or less."],
    ["saturation","Saturation",-2,2,1,"Colour strength."],
    ["sharpness","Sharpness",-3,3,1,"Edge detail."],
    ["denoise","Denoise",0,8,1,"Smooth sensor noise. Higher is smoother."],
    ["ae_level","Exposure level",-2,2,1,"Bias the auto exposure brighter or darker."],
    ["gainceiling","Gain ceiling",0,6,1,"Upper limit for sensor gain."],
    ["agc_gain","Manual gain",0,30,1,"Fixed gain. Use with auto gain off."],
    ["ae_value","Manual exposure",0,1200,1,"Fixed exposure. Use with auto exposure off."],
    ["special_effect","Special effect",0,6,1,"Sensor colour effect."],
    ["wb_mode","White balance mode",0,4,1,"Fixed white balance preset."]
  ];
  const TOGGLES = [
    ["awb","Auto white balance","Let the sensor choose white balance."],
    ["awb_gain","AWB gain","Apply the auto white balance gain."],
    ["aec","Auto exposure","Let the sensor choose exposure."],
    ["aec2","DSP auto exposure","Second auto exposure stage."],
    ["agc","Auto gain","Let the sensor choose gain."],
    ["bpc","Black pixel correction","Fix black pixel defects."],
    ["wpc","White pixel correction","Fix white pixel defects."],
    ["raw_gma","Raw gamma","Apply gamma to raw pixels."],
    ["lenc","Lens correction","Correct lens shading."],
    ["dcw","Downsize enable","Let the sensor downsize frames."],
    ["hmirror","Mirror horizontally","Flip the picture left to right."],
    ["vflip","Flip vertically","Flip the picture upside down."],
    ["colorbar","Colour bar","Show the test pattern instead of the camera."]
  ];
  const DEFAULTS = {brightness:0,contrast:0,saturation:0,sharpness:0,denoise:0,
    ae_level:0,gainceiling:0,agc_gain:0,ae_value:204,special_effect:0,wb_mode:0,
    awb:1,awb_gain:1,aec:1,aec2:0,agc:1,bpc:0,wpc:1,raw_gma:1,lenc:1,dcw:1,
    hmirror:0,vflip:0,colorbar:0};
  let current = {};

  function render(){
    $("tuneSliders").innerHTML = SLIDERS.map(function(t){
      return '<div class="slider" title="' + t[5] + '">' +
        '<div class="head"><label for="tune_' + t[0] + '">' + t[1] + "</label>" +
        '<output id="val_' + t[0] + '"></output></div>' +
        '<input type="range" id="tune_' + t[0] + '" min="' + t[2] + '" max="' + t[3] +
        '" step="' + t[4] + '" oninput="document.getElementById(\'val_' + t[0] +
        '\').value=this.value" onchange="setVar(\'' + t[0] + '\',this.value)"></div>';
    }).join("");
    $("tuneToggles").innerHTML = TOGGLES.map(function(t){
      return '<label title="' + t[2] + '"><input type="checkbox" id="tune_' + t[0] +
        '" onchange="setVar(\'' + t[0] + '\',this.checked?1:0)"> ' + t[1] + "</label>";
    }).join("");
  }

  function fill(){
    SLIDERS.forEach(function(t){
      const el = $("tune_" + t[0]);
      if (el && current[t[0]] !== undefined){
        el.value = current[t[0]];
        $("val_" + t[0]).value = current[t[0]];
      }
    });
    TOGGLES.forEach(function(t){
      const el = $("tune_" + t[0]);
      if (el) el.checked = !!current[t[0]];
    });
  }

  async function load(){
    try{
      current = await (await XC.api("/sensor")).json();
      render(); fill();
    }catch(e){ XC.msg("Could not read the settings. " + e.message, "err"); }
  }

  window.setVar = async function(k, v){
    try{
      await XC.api("/control?var=" + encodeURIComponent(k) + "&val=" + encodeURIComponent(v));
      current[k] = Number(v);
      XC.msg(k.replace(/_/g, " ") + " set to " + v + ".", "ok");
    }catch(e){
      XC.msg("Could not set " + k.replace(/_/g, " ") + ". " + e.message, "err");
      await load();
    }
  };

  window.resetTuning = async function(){
    XC.msg("Resetting tuning…");
    const keys = Object.keys(DEFAULTS);
    for (let i = 0; i < keys.length; i++) await window.setVar(keys[i], DEFAULTS[keys[i]]);
    await load();
    XC.msg("Image tuning is back to defaults.", "ok");
  };

  load();
})();
</script>
)html");

  return pageEnd(req, NULL);
}

// ---------------------------------------------------------------------------
// Capture one still.
// ---------------------------------------------------------------------------
static esp_err_t still_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "Capture", true);

  pageAddStr(R"html(<section class="panel">
    <h2>One picture</h2>
    <p class="sub">The camera takes one JPEG frame and sends it to this device. Your browser saves it in Downloads. An SD card is not needed.</p>
    <div class="bar-buttons">
      <button class="primary" onclick="shot(false)" title="Download one JPEG frame to this device">Save still</button>
      <button onclick="shot(true)" title="Capture one frame, keep a copy on the SD card, and download it">Save still and keep on SD</button>
    </div>
  </section>
  <section class="panel">
    <h2>For apps</h2>
    <p class="sub">Use <code>/capture</code> for one frame, and <code>/sensor</code> for every current setting. Both need the device login when one is set.</p>
  </section>
  <div id="msg" role="status" aria-live="polite"></div>
)html");

  pageAddStr(R"html(<script>
(function(){
  "use strict";
  window.shot = async function(saveToSd){
    XC.msg("Capturing…");
    try{
      const r = await XC.api("/capture?save=" + (saveToSd ? 1 : 0));
      const blob = await r.blob();
      if (!blob.size || blob.type.indexOf("image") !== 0) throw new Error("no picture returned");
      const url = URL.createObjectURL(blob);
      const a = document.createElement("a");
      a.href = url; a.download = "xiaocam_" + Date.now() + ".jpg";
      document.body.appendChild(a); a.click(); a.remove();
      setTimeout(function(){ URL.revokeObjectURL(url); }, 4000);
      XC.msg("Still saved (" + Math.round(blob.size / 1024) + " KB).", "ok");
    }catch(e){ XC.msg("Capture failed. " + e.message, "err"); }
  };
})();
</script>
)html");

  return pageEnd(req, NULL);
}

// ---------------------------------------------------------------------------
// Audio: record from the PDM microphone to a WAV file.
// ---------------------------------------------------------------------------
// The Sense board has a MEMS microphone wired as PDM: clock on GPIO42, data on
// GPIO41. It uses I2S port 0, which the camera does not touch (the camera uses
// LEDC for its clock), so audio and video can run together.
//
// The ESP32-S3 is a 32-bit chip, so the microphone is mono 16-bit PCM. A WAV
// header is built by hand; see http://soundfile.sapp.org/doc/WaveFormat/.
static const uint32_t AUDIO_SAMPLE_RATE = 16000;
static const uint8_t  AUDIO_BITS        = 16;
static const uint8_t  AUDIO_CHANNELS    = 1;
static const size_t   AUDIO_HEADER_SIZE = 44;

static i2s_chan_handle_t g_micRx = NULL;
static bool     g_audioBusy = false;
static uint32_t g_audioCounter = 0;

// Open the microphone once. Returns false when the I2S driver says no, for
// example on a plain XIAO ESP32-S3 with no Sense expansion board.
static bool ensureMic() {
  if (g_micRx) return true;

  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chan_cfg.auto_clear = true;
  if (i2s_new_channel(&chan_cfg, NULL, &g_micRx) != ESP_OK) {
    g_micRx = NULL;
    Serial.println("[mic] i2s_new_channel failed");
    return false;
  }

  i2s_pdm_rx_config_t pdm_cfg = {};
  pdm_cfg.clk_cfg  = I2S_PDM_RX_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE);
  pdm_cfg.slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                    I2S_SLOT_MODE_MONO);
  pdm_cfg.gpio_cfg.clk = GPIO_NUM_42;   // PDM clock
  pdm_cfg.gpio_cfg.din = GPIO_NUM_41;   // PDM data
  pdm_cfg.gpio_cfg.invert_flags.clk_inv = false;

  if (i2s_channel_init_pdm_rx_mode(g_micRx, &pdm_cfg) != ESP_OK) {
    i2s_del_channel(g_micRx);
    g_micRx = NULL;
    Serial.println("[mic] PDM init failed");
    return false;
  }
  if (i2s_channel_enable(g_micRx) != ESP_OK) {
    i2s_del_channel(g_micRx);
    g_micRx = NULL;
    Serial.println("[mic] enable failed");
    return false;
  }
  Serial.println("[mic] PDM microphone ready (GPIO41 data, GPIO42 clock)");
  return true;
}

// Fill the 44-byte PCM WAV header for a mono 16-bit stream.
// Every multi-byte field is little-endian. The (uint8_t) casts are explicit
// on purpose: AUDIO_SAMPLE_RATE is 16000 (0x3E80), so bytes 24-27 must be
// 0x80, 0x3E, 0x00, 0x00. Without the casts the compiler warns about the
// value not fitting in a byte (-Woverflow) even though the result is right.
static void makeWavHeader(uint8_t *h, uint32_t dataBytes) {
  const uint32_t byteRate = AUDIO_SAMPLE_RATE * AUDIO_CHANNELS * (AUDIO_BITS / 8);
  const uint32_t fileSize = dataBytes + AUDIO_HEADER_SIZE - 8;
  const uint16_t blockAlign = AUDIO_CHANNELS * (AUDIO_BITS / 8);
  memcpy(h, "RIFF", 4);
  h[4] = (uint8_t)(fileSize);        h[5] = (uint8_t)(fileSize >> 8);
  h[6] = (uint8_t)(fileSize >> 16);  h[7] = (uint8_t)(fileSize >> 24);
  memcpy(h + 8, "WAVEfmt ", 8);
  h[16] = 16; h[17] = 0; h[18] = 0; h[19] = 0;                 // Subchunk1Size
  h[20] = 1;  h[21] = 0;                                       // PCM
  h[22] = (uint8_t)AUDIO_CHANNELS; h[23] = 0;
  h[24] = (uint8_t)(AUDIO_SAMPLE_RATE);       h[25] = (uint8_t)(AUDIO_SAMPLE_RATE >> 8);
  h[26] = (uint8_t)(AUDIO_SAMPLE_RATE >> 16); h[27] = (uint8_t)(AUDIO_SAMPLE_RATE >> 24);
  h[28] = (uint8_t)(byteRate);       h[29] = (uint8_t)(byteRate >> 8);
  h[30] = (uint8_t)(byteRate >> 16); h[31] = (uint8_t)(byteRate >> 24);
  h[32] = (uint8_t)(blockAlign); h[33] = (uint8_t)(blockAlign >> 8);
  h[34] = (uint8_t)AUDIO_BITS; h[35] = 0;
  memcpy(h + 36, "data", 4);
  h[40] = (uint8_t)(dataBytes);       h[41] = (uint8_t)(dataBytes >> 8);
  h[42] = (uint8_t)(dataBytes >> 16); h[43] = (uint8_t)(dataBytes >> 24);
}

// Read exactly `bytes` from the microphone into `dst`. The read is blocking,
// so the caller is held for the length of the recording.
static bool recordPcm(uint8_t *dst, size_t bytes, size_t *outRead) {
  size_t total = 0;
  const uint32_t started = millis();
  while (total < bytes) {
    size_t got = 0;
    esp_err_t err = i2s_channel_read(g_micRx, dst + total, bytes - total, &got, 2000);
    if (err != ESP_OK) {
      Serial.printf("[mic] read failed: 0x%x\n", err);
      break;
    }
    total += got;
    // Never hang the device if the read stalls.
    if ((uint32_t)(millis() - started) > (uint32_t)(30000 + (bytes / 32))) break;
  }
  *outRead = total;
  return total > 0;
}

// GET /audio?seconds=N&save=0|1
// Records from the microphone and returns a WAV file in the response body, so
// the browser saves it to the phone or computer. With save=1 a copy also goes
// into the current clip folder on the SD card.
static esp_err_t audio_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  int seconds = 10;
  bool saveToSd = false;
  char query[96] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char v[16] = {0};
    if (httpd_query_key_value(query, "seconds", v, sizeof(v)) == ESP_OK) {
      seconds = atoi(v);
    }
    if (httpd_query_key_value(query, "save", v, sizeof(v)) == ESP_OK) {
      saveToSd = (atoi(v) != 0);
    }
  }
  if (seconds < 1) seconds = 1;
  if (seconds > 30) seconds = 30;   // 30 s is 960 KB of PSRAM; keep a ceiling

  if (g_audioBusy) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Microphone is busy");
    return ESP_FAIL;
  }
  if (!ensureMic()) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "Microphone not available on this board");
    return ESP_FAIL;
  }

  const size_t want = (size_t)seconds * AUDIO_SAMPLE_RATE * (AUDIO_BITS / 8) * AUDIO_CHANNELS;
  uint8_t *buf = (uint8_t *)ps_malloc(want);
  if (!buf) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Not enough memory for that length");
    return ESP_FAIL;
  }

  g_audioBusy = true;
  Serial.printf("[mic] recording %d s (%u bytes)\n", seconds, (unsigned)want);
  size_t got = 0;
  const bool ok = recordPcm(buf, want, &got);
  g_audioBusy = false;

  if (!ok || got == 0) {
    free(buf);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Recording failed");
    return ESP_FAIL;
  }

  uint8_t header[AUDIO_HEADER_SIZE];
  makeWavHeader(header, (uint32_t)got);

  // Optional copy on the SD card, inside the current clip folder so it travels
  // with the clip when that is downloaded.
  if (saveToSd && g_sdAvailable && g_currentClipDir[0]) {
    char path[64];
    snprintf(path, sizeof(path), "%s/audio_%06lu.wav",
             g_currentClipDir, (unsigned long)g_audioCounter++);
    if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
      File f = SD.open(path, FILE_WRITE);
      if (f) {
        f.write(header, AUDIO_HEADER_SIZE);
        f.write(buf, got);
        f.close();
        Serial.printf("[mic] saved %s\n", path);
      }
      xSemaphoreGive(g_sd_mutex);
    }
  }

  char disp[64];
  snprintf(disp, sizeof(disp), "attachment; filename=\"xiaocam_%lu.wav\"",
           (unsigned long)(millis() / 1000));
  httpd_resp_set_type(req, "audio/wav");
  httpd_resp_set_hdr(req, "Content-Disposition", disp);
  httpd_resp_send_chunk(req, (const char *)header, AUDIO_HEADER_SIZE);
  httpd_resp_send_chunk(req, (const char *)buf, got);
  httpd_resp_send_chunk(req, NULL, 0);
  free(buf);
  return ESP_OK;
}

// ---------------------------------------------------------------------------
// Audio page.
// ---------------------------------------------------------------------------
static esp_err_t sound_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "Audio", true);

  pageAddStr(R"html(<section class="panel">
    <h2>Record sound</h2>
    <p class="sub">The microphone is on the Sense expansion board. The recording is saved to this device (the phone or computer you are using). It also works without an SD card.</p>
    <label for="secs">Length</label>
    <select id="secs" title="How long to record">
      <option value="5">5 seconds</option>
      <option value="10" selected>10 seconds</option>
      <option value="15">15 seconds</option>
      <option value="30">30 seconds</option>
    </select>
    <div class="bar-buttons">
      <button class="primary" id="btnRec" onclick="record(false)" title="Record and save the file to this device">Save to this device</button>
      <button onclick="record(true)" title="Record, save to this device, and keep a copy in the current clip folder on the SD card">Save to this device and SD</button>
    </div>
    <div id="msg" role="status" aria-live="polite"></div>
  </section>
  <section class="panel">
    <h2>For apps</h2>
    <p class="sub">Use <code>/audio?seconds=10</code> for a WAV file in the response. Add <code>&amp;save=1</code> to keep a copy on the SD card. The longest recording is 30 seconds.</p>
  </section>
)html");

  pageAddStr(R"html(<script>
(function(){
  "use strict";
  window.record = async function(saveToSd){
    const secs = document.getElementById("secs").value;
    const btn = document.getElementById("btnRec");
    btn.disabled = true;
    XC.msg("Recording " + secs + " seconds…");
    try{
      const r = await XC.api("/audio?seconds=" + secs + "&save=" + (saveToSd ? 1 : 0));
      const blob = await r.blob();
      if (!blob.size) throw new Error("empty recording");
      const url = URL.createObjectURL(blob);
      const a = document.createElement("a");
      a.href = url;
      a.download = "xiaocam_" + Date.now() + ".wav";
      document.body.appendChild(a); a.click(); a.remove();
      setTimeout(function(){ URL.revokeObjectURL(url); }, 4000);
      XC.msg("Saved " + Math.round(blob.size / 1024) + " KB to this device" +
             (saveToSd ? " and to the SD card." : "."), "ok");
    }catch(e){
      XC.msg("Recording failed. " + e.message, "err");
    }finally{
      btn.disabled = false;
    }
  };
})();
</script>
)html");

  return pageEnd(req, NULL);
}

// ---------------------------------------------------------------------------
// Tools: Wi-Fi scan, Bluetooth scan, PIN check and USB keystrokes.
// ---------------------------------------------------------------------------
// The Tools page is a separate screen for bench work: it lists nearby Wi-Fi
// networks and Bluetooth Low Energy devices, rates a PIN, and can type text
// into a computer over the USB cable (the ESP32-S3 has a native USB port and
// can present itself as a keyboard).
//
// Nothing here attacks another device. The Wi-Fi and Bluetooth lists are plain
// scans of what is in the air, and the PIN check runs in the browser on a PIN
// that you type in. The keyboard output goes only to the computer this board
// is plugged into.

// GET /blescan?seconds=N -> JSON list of nearby BLE advertisers.
// Scanning runs while the camera advertises, so the phone app can still find
// it. One scan at a time; the handler blocks for the scan length.
static esp_err_t blescan_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  if (!g_bleEnabled) {
    // A clear message beats an empty list: the radio is off by a setting.
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    const char *msg = "{\"error\":\"Bluetooth is off. Turn it on in Settings, then reboot.\"}";
    return httpd_resp_send(req, msg, strlen(msg));
  }

  int seconds = 6;
  char query[64] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char v[12] = {0};
    if (httpd_query_key_value(query, "seconds", v, sizeof(v)) == ESP_OK) seconds = atoi(v);
  }
  if (seconds < 2) seconds = 2;
  if (seconds > 10) seconds = 10;

  BLEScan *scan = BLEDevice::getScan();
  if (!scan) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Bluetooth scan unavailable");
    return ESP_FAIL;
  }

  // Active scan asks every device for its name; passive would be quieter but
  // most phones would show up without a name.
  scan->setActiveScan(true);
  scan->setInterval(100);
  scan->setWindow(99);

  // NimBLE starts a scan and hands out the collected results separately; the
  // old POINTER to results no longer exists.
  // The length is in MILLISECONDS. With the number of seconds here a 6-second
  // scan lasted 6 ms, so the list was always empty after the NimBLE move.
  if (!scan->start((uint32_t)seconds * 1000, /*is_continue=*/false)) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Bluetooth scan did not start");
    return ESP_FAIL;
  }

  // start() only asks the radio to scan and returns at once; the old Bluedroid
  // call sat still for the whole scan. Collecting the results straight away
  // therefore always gave an empty list. Wait for the scan to end instead.
  const uint32_t scanStart = millis();
  const uint32_t limit = (uint32_t)seconds * 1000 + 2000;
  while (scan->isScanning() && (uint32_t)(millis() - scanStart) < limit) {
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  if (scan->isScanning()) scan->stop();   // the driver did not stop by itself

  BLEScanResults found = scan->getResults();
  const int seen = found.getCount();
  // One line per request: the page shows the list, the serial log shows whether
  // the radio scanned at all when the list comes back empty.
  Serial.printf("[ble] scan %d s finished, %d device(s)\n", seconds, seen);

  String json = "[";
  int written = 0;
  for (int i = 0; i < seen && written < 30; ++i) {
    const BLEAdvertisedDevice* dev = found.getDevice(i);
    if (!dev) continue;

    String name = dev->getName().c_str();
    if (name.length() == 0) name = "(no name)";
    name.replace("\\", "\\\\");
    name.replace("\"", "\\\"");

    if (written) json += ",";
    json += "{\"name\":\"" + name + "\"";
    json += ",\"addr\":\"" + String(dev->getAddress().toString().c_str()) + "\"";
    json += ",\"rssi\":" + String(dev->getRSSI());
    json += "}";
    written++;
  }
  json += "]";

  scan->clearResults();   // release the scan buffer before the next request

  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json.c_str(), json.length());
}

#ifdef XIAO_HAS_USB_HID
// Bring the USB port up as a keyboard plus the usual serial port. The web UI
// keeps working over Wi-Fi; the USB cable only carries keystrokes.
static bool ensureUsbHid() {
  static bool started = false;
  if (started) return true;
  USB.begin();
  UsbKeyboard.begin();
  started = true;
  Serial.println("[hid] USB keyboard ready");
  return true;
}
#endif

// POST /hid?enter=1  with the text in the request body.
// Sends the text to the computer the board is plugged into. Plain US layout.
static esp_err_t hid_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

#ifdef XIAO_HAS_USB_HID
  if (req->content_len > 512) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Text too long (512 bytes max)");
    return ESP_FAIL;
  }

  static char body[520];
  int received = 0;
  while (received < (int)req->content_len) {
    const int r = httpd_req_recv(req, body + received, req->content_len - received);
    if (r <= 0) {
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body read failed");
      return ESP_FAIL;
    }
    received += r;
  }
  body[received] = '\0';

  bool pressEnter = false;
  char query[48] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char v[12] = {0};
    if (httpd_query_key_value(query, "enter", v, sizeof(v)) == ESP_OK) pressEnter = (atoi(v) != 0);
  }

  ensureUsbHid();
  delay(150);   // let the host enumerate the new device

  for (int i = 0; i < received; ++i) {
    const char c = body[i];
    if (c == '\n') UsbKeyboard.write(KEY_RETURN);
    else          UsbKeyboard.write((uint8_t)c);
    delay(8);   // a small gap stops fast hosts from dropping characters
  }
  if (pressEnter) {
    UsbKeyboard.write(KEY_RETURN);
    delay(8);
  }

  httpd_resp_set_type(req, "application/json");
  String j = "{\"sent\":" + String(received) + ",\"enter\":" + String(pressEnter ? 1 : 0) + "}";
  return httpd_resp_send(req, j.c_str(), j.length());
#else
  httpd_resp_send_err(req, HTTPD_501_METHOD_NOT_IMPLEMENTED, "USB keyboard is not built in");
  return ESP_FAIL;
#endif
}

// ---------------------------------------------------------------------------
// Tools page.
// ---------------------------------------------------------------------------
static esp_err_t tools_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "Tools", true);

  pageAddStr(R"html(<section class="panel">
    <h2>Wi-Fi networks</h2>
    <p class="sub">A plain scan of what is in the air near the camera. Nothing connects.</p>
    <div class="bar-buttons"><button class="primary" id="btnWifi" onclick="scanWifi()" title="Look for Wi-Fi networks nearby">Scan Wi-Fi</button></div>
    <div class="list" id="wifiList" style="margin-top:10px"></div>
  </section>
  <section class="panel">
    <h2>Bluetooth devices</h2>
    <p class="sub">Nearby Bluetooth Low Energy devices. The scan runs for up to 10 seconds.</p>
    <div class="bar-buttons"><button id="btnBle" onclick="scanBle()" title="Look for Bluetooth devices nearby">Scan Bluetooth</button></div>
    <div class="list" id="bleList" style="margin-top:10px"></div>
  </section>
  <section class="panel">
    <h2>PIN check</h2>
    <p class="sub">How easy is a 4 to 8 digit PIN to guess? This runs here in the page. Nothing is sent to the camera.</p>
    <label for="pin">PIN</label>
    <input id="pin" type="text" inputmode="numeric" maxlength="8" placeholder="1234" autocomplete="off" title="Type the PIN you want to check">
    <div class="bar-buttons"><button onclick="checkPin()" title="Rate this PIN">Check</button></div>
    <div id="pinMsg" role="status" aria-live="polite"></div>
  </section>
  <section class="panel">
    <h2>Type on this computer</h2>
    <p class="sub">Plug the camera into a computer with a USB data cable. The board then types as a keyboard. The web page keeps working over Wi-Fi. Use a US keyboard layout. Test in a text editor first.</p>
    <label for="keys">Text to type</label>
    <textarea id="keys" rows="3" placeholder="Hello from XiaoCam" spellcheck="false" title="The text the computer receives"></textarea>
    <div class="bar-buttons">
      <button class="primary" onclick="sendKeys(true)" title="Type this text and press Enter">Type and Enter</button>
      <button onclick="sendKeys(false)" title="Type this text without Enter">Type only</button>
    </div>
  </section>
  <div id="msg" role="status" aria-live="polite"></div>
)html");

  pageAddStr(R"html(<script>
(function(){
  "use strict";
  const rows = function(list, empty){
    if (!list) return '<div class="row"><span>' + empty + '</span></div>';
    return list;
  };
  const bar = function(rssi){
    // -30 dBm is excellent, -90 dBm is the edge of usable.
    const pct = Math.max(4, Math.min(100, Math.round((rssi + 100) * 1.4)));
    return '<span style="display:inline-flex;align-items:center;gap:6px"><i style="display:inline-block;width:' +
           Math.round(pct / 5) + 'px;height:8px;background:var(--amber);border-radius:2px"></i>' + rssi + ' dBm</span>';
  };

  window.scanWifi = async function(){
    const btn = XC.$("btnWifi"), out = XC.$("wifiList");
    btn.disabled = true;
    out.innerHTML = '<div class="row"><span>Scanning…</span></div>';
    try{
      const j = await (await XC.api("/scan")).json();
      if (!j.length) { out.innerHTML = rows(null, "No networks found."); }
      else {
        j.sort(function(a, b){ return b.rssi - a.rssi; });
        out.innerHTML = j.map(function(n){
          return '<div class="row"><span>' + n.ssid.replace(/</g, "&lt;") +
                 (n.lock ? ' 🔒' : '') + '<br><span class="sub" style="margin:0">ch ' + n.ch + '</span></span>' +
                 bar(n.rssi) + '</div>';
        }).join("");
      }
      XC.msg(j.length + " Wi-Fi network(s) found.", "ok");
    }catch(e){
      out.innerHTML = rows(null, "Scan failed.");
      XC.msg("Wi-Fi scan failed. " + e.message, "err");
    }finally{ btn.disabled = false; }
  };

  window.scanBle = async function(){
    const btn = XC.$("btnBle"), out = XC.$("bleList");
    btn.disabled = true;
    out.innerHTML = '<div class="row"><span>Scanning… up to 10 seconds</span></div>';
    try{
      const j = await (await XC.api("/blescan?seconds=6")).json();
      if (j.error) { out.innerHTML = rows(null, j.error); XC.msg(j.error, "err"); return; }
      if (!j.length) { out.innerHTML = rows(null, "No Bluetooth devices found."); }
      else {
        j.sort(function(a, b){ return b.rssi - a.rssi; });
        out.innerHTML = j.map(function(d){
          return '<div class="row"><span>' + d.name.replace(/</g, "&lt;") +
                 '<br><span class="sub" style="margin:0">' + d.addr + '</span></span>' + bar(d.rssi) + '</div>';
        }).join("");
      }
      XC.msg(j.length + " Bluetooth device(s) found.", "ok");
    }catch(e){
      out.innerHTML = rows(null, "Scan failed.");
      XC.msg("Bluetooth scan failed. " + e.message, "err");
    }finally{ btn.disabled = false; }
  };

  // Common PINs. A short list is enough: it covers the ones people really use.
  const COMMON = ["0000","1111","1212","1234","1004","2000","2001","2222","2580","4321",
                  "4444","5555","5683","6666","6969","7777","8888","9999","1122","1313",
                  "0852","1478","1590","1999","1998","2020","1010","1230","1235","7778"];

  window.checkPin = function(){
    const pin = XC.$("pin").value.trim();
    const out = XC.$("pinMsg");
    out.className = "";
    if (!/^[0-9]{4,8}$/.test(pin)) { out.className = "err"; out.textContent = "Use 4 to 8 digits only."; return; }
    if (COMMON.indexOf(pin) >= 0) {
      out.className = "err";
      out.textContent = "Very common PIN. A person can guess this in seconds. Pick another.";
      return;
    }
    const allSame = /^(\d)\1+$/.test(pin);
    const straight = "0123456789".indexOf(pin) >= 0 || "9876543210".indexOf(pin) >= 0;
    if (allSame || straight) {
      out.className = "err";
      out.textContent = "Pattern PIN (repeated or in order). Easy to guess. Pick another.";
      return;
    }
    if (pin.length < 6) {
      out.className = "warn";
      out.textContent = "Not obvious, but 4 or 5 digits is still weak. 6 or more is much safer.";
      return;
    }
    out.className = "ok";
    out.textContent = "Good. No common pattern. 6 or more digits is much safer than 4.";
  };

  window.sendKeys = async function(enter){
    const text = XC.$("keys").value;
    if (!text) { XC.msg("Type some text first.", "err"); return; }
    XC.msg("Sending…");
    try{
      const r = await XC.api("/hid?enter=" + (enter ? 1 : 0), {method: "POST", body: text,
        headers: {"Content-Type": "text/plain"}});
      const j = await r.json();
      XC.msg("Sent " + j.sent + " character(s) to the computer.", "ok");
    }catch(e){ XC.msg("Send failed. " + e.message, "err"); }
  };
})();
</script>
)html");

  return pageEnd(req, NULL);
}

// ---------------------------------------------------------------------------
// Hardware: battery gauge, button/touch inputs, and an I2C scanner.
// ---------------------------------------------------------------------------
// The XIAO ESP32-S3 (and the Sense) has NO battery-sense pin of its own: Seeed
// wires BAT+ to the charger only. A percentage therefore needs two equal
// resistors from BAT+ to a free ADC pin (D0 by default) and from that pin to
// GND. This code reads that divider, scales it back up, and turns the voltage
// into a percentage with a lithium-cell curve. If the divider is missing the
// pin reads near zero, and the page says so instead of showing a fake number.
//
// The same idea applies to a button: the board cannot know what is soldered to
// a pin, so it looks for a change. A button to GND pulls its pin low against
// the internal pull-up. A touch pad changes the touch reading. You press the
// button during a short window, the page reports which pin moved, and you then
// choose what that pin should do.
//
// Free pins with the camera, SD card and microphone all wired:
//   D0=1 D1=2 D2=3 D3=4 D4=5 D5=6 (all touch-capable), D6=43, D7=44.
// D4/D5 are also the usual I2C pins, so do not use them for a button while an
// I2C device is on the bus.

struct HardwarePin {
  uint8_t gpio;
  const char *label;   // silkscreen name
  bool touchCapable;   // TOUCH1..TOUCH6 on the ESP32-S3
};

static const HardwarePin HARDWARE_PINS[] = {
  { 1, "D0", true}, { 2, "D1", true}, { 3, "D2", true}, { 4, "D3", true},
  { 5, "D4", true}, { 6, "D5", true}, {43, "D6", false}, {44, "D7", false},
};
static const int HARDWARE_PIN_COUNT = sizeof(HARDWARE_PINS) / sizeof(HARDWARE_PINS[0]);

// What a pin does when it is pressed. 0 means "not used".
enum ButtonAction { BTN_NONE = 0, BTN_PHOTO = 1, BTN_VIDEO = 2, BTN_AUDIO = 3 };

static uint8_t g_btnAction[50];        // index = GPIO number, 0 = unused
static int     g_batPin   = 1;         // D0
static float   g_batRatio = 2.0f;      // equal resistors
static int     g_i2cSda   = 5;         // D4
static int     g_i2cScl   = 6;         // D5

static volatile bool g_btnPhotoWanted = false;
static volatile bool g_btnAudioWanted = false;

static const char *actionName(uint8_t a) {
  switch (a) {
    case BTN_PHOTO: return "photo";
    case BTN_VIDEO: return "video";
    case BTN_AUDIO: return "audio";
    default:        return "none";
  }
}

// Load the input map and the battery settings from NVS.
static void loadHardwareConfig() {
  Preferences prefs;
  if (!prefs.begin("xicamcfg", true)) return;
  g_batPin   = prefs.getInt("batPin", 1);
  g_batRatio = (float)prefs.getInt("batRatioX100", 200) / 100.0f;
  g_i2cSda   = prefs.getInt("i2cSda", 5);
  g_i2cScl   = prefs.getInt("i2cScl", 6);
  for (int i = 0; i < HARDWARE_PIN_COUNT; ++i) {
    char key[12];
    snprintf(key, sizeof(key), "btn%d", HARDWARE_PINS[i].gpio);
    g_btnAction[HARDWARE_PINS[i].gpio] = (uint8_t)prefs.getInt(key, 0);
  }
  prefs.end();
}

static void saveHardwareConfig() {
  Preferences prefs;
  if (!prefs.begin("xicamcfg", false)) return;
  prefs.putInt("batPin", g_batPin);
  prefs.putInt("batRatioX100", (int)(g_batRatio * 100.0f));
  prefs.putInt("i2cSda", g_i2cSda);
  prefs.putInt("i2cScl", g_i2cScl);
  for (int i = 0; i < HARDWARE_PIN_COUNT; ++i) {
    char key[12];
    snprintf(key, sizeof(key), "btn%d", HARDWARE_PINS[i].gpio);
    prefs.putInt(key, (int)g_btnAction[HARDWARE_PINS[i].gpio]);
  }
  prefs.end();
}

// Read the battery divider. Returns false when no divider is fitted.
// 16 samples with a short gap: one ADC reading is noisy, and the gap keeps the
// ESP32 ADC from averaging correlated samples.
static bool readBattery(uint32_t *batteryMv, uint8_t *percent) {
  // First call: make the pin an analog input, then set the 0-3.1 V range.
  // analogReadMilliVolts() is what configures the ADC channel.
  static bool configured = false;
  if (!configured) {
    pinMode(g_batPin, INPUT);
    (void)analogReadMilliVolts(g_batPin);
    analogSetPinAttenuation(g_batPin, ADC_11db);
    configured = true;
  }

  uint32_t sum = 0;
  for (int i = 0; i < 16; ++i) {
    sum += analogReadMilliVolts(g_batPin);
    delay(2);
  }
  const uint32_t pinMv = sum / 16;
  const uint32_t batMv = (uint32_t)((float)pinMv * g_batRatio);
  *batteryMv = batMv;

  // A cell below 3.0 V is dead or absent; above 4.4 V means the divider or the
  // ratio is wrong. Both cases report "not present" rather than a wrong number.
  if (batMv < 3000 || batMv > 4400) {
    *percent = 0;
    return false;
  }

  // Open-circuit lithium curve, 3.20 V to 4.20 V.
  static const struct { uint32_t mv; uint8_t pct; } CURVE[] = {
    {4200, 100}, {4100, 90}, {4000, 80}, {3900, 70}, {3800, 60},
    {3700, 45},  {3600, 30}, {3500, 20}, {3400, 10}, {3300, 5}, {3200, 0},
  };
  if (batMv >= CURVE[0].mv) { *percent = 100; return true; }
  for (size_t i = 1; i < sizeof(CURVE) / sizeof(CURVE[0]); ++i) {
    if (batMv >= CURVE[i].mv) {
      const uint32_t hi = CURVE[i - 1].mv, lo = CURVE[i].mv;
      const uint8_t hiP = CURVE[i - 1].pct, loP = CURVE[i].pct;
      const float t = (float)(batMv - lo) / (float)(hi - lo);
      *percent = (uint8_t)(loP + t * (hiP - loP));
      return true;
    }
  }
  *percent = 0;
  return true;
}

// GET /power?detect=1  -> battery reading and the current divider settings.
// POST /power?pin=N&ratio=2.0 -> save the divider pin and ratio.
static esp_err_t power_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  char query[128] = {0};
  const bool haveQuery = (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK);

  if (req->method == HTTP_POST && haveQuery) {
    char v[16] = {0};
    if (httpd_query_key_value(query, "pin", v, sizeof(v)) == ESP_OK) {
      const int pin = atoi(v);
      bool ok = false;
      for (int i = 0; i < HARDWARE_PIN_COUNT; ++i) if (HARDWARE_PINS[i].gpio == pin) ok = true;
      if (!ok) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Pick one of the free pins");
        return ESP_FAIL;
      }
      g_batPin = pin;
    }
    if (httpd_query_key_value(query, "ratio", v, sizeof(v)) == ESP_OK) {
      const float r = atof(v);
      if (r < 1.0f || r > 5.0f) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Ratio must be between 1 and 5");
        return ESP_FAIL;
      }
      g_batRatio = r;
    }
    saveHardwareConfig();
    (void)analogReadMilliVolts(g_batPin);   // configure the new pin as an input
    analogSetPinAttenuation(g_batPin, ADC_11db);
  }

  uint32_t mv = 0;
  uint8_t pct = 0;
  const bool present = readBattery(&mv, &pct);

  String j = "{\"present\":";
  j += present ? "true" : "false";
  j += ",\"pin\":" + String(g_batPin);
  j += ",\"ratio\":" + String(g_batRatio, 2);
  j += ",\"mv\":" + String(mv);
  j += ",\"percent\":" + String(pct);
  j += "}";
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, j.c_str(), j.length());
}

// GET /inputs?detect=MS
// Without detect: report every free pin and the stored action map.
// With detect: watch for a change for MS milliseconds (max 10 s) and list the
// pins that moved. That is how a button with unknown wiring is found: the page
// tells you to press it while the window is open.
static esp_err_t inputs_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  int detectMs = 0;
  char query[96] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char v[12] = {0};
    if (httpd_query_key_value(query, "detect", v, sizeof(v)) == ESP_OK) detectMs = atoi(v);
  }
  if (detectMs < 500) detectMs = 0;
  if (detectMs > 10000) detectMs = 10000;

  // Baseline for every pin: pull-up on, touch reading taken once.
  int level[HARDWARE_PIN_COUNT];
  int touch[HARDWARE_PIN_COUNT];
  bool moved[HARDWARE_PIN_COUNT];
  for (int i = 0; i < HARDWARE_PIN_COUNT; ++i) {
    pinMode(HARDWARE_PINS[i].gpio, INPUT_PULLUP);
    delay(2);
    level[i] = digitalRead(HARDWARE_PINS[i].gpio);
    touch[i] = HARDWARE_PINS[i].touchCapable ? touchRead(HARDWARE_PINS[i].gpio) : -1;
    moved[i] = false;
  }

  if (detectMs > 0) {
    const uint32_t start = millis();
    while ((uint32_t)(millis() - start) < (uint32_t)detectMs) {
      for (int i = 0; i < HARDWARE_PIN_COUNT; ++i) {
        const int lv = digitalRead(HARDWARE_PINS[i].gpio);
        if (lv != level[i]) moved[i] = true;
        if (HARDWARE_PINS[i].touchCapable) {
          const int tv = touchRead(HARDWARE_PINS[i].gpio);
          // A finger drops the reading by a clear margin; a small drift does not.
          if (touch[i] > 0 && tv > 0 && abs(tv - touch[i]) > (touch[i] / 4)) moved[i] = true;
          touch[i] = tv > 0 ? (touch[i] * 3 + tv) / 4 : tv;
        }
      }
      delay(25);
    }
  }

  String j = "{\"pins\":[";
  for (int i = 0; i < HARDWARE_PIN_COUNT; ++i) {
    if (i) j += ",";
    j += "{\"gpio\":" + String(HARDWARE_PINS[i].gpio);
    j += ",\"label\":\"" + String(HARDWARE_PINS[i].label) + "\"";
    j += ",\"touch\":" + String(HARDWARE_PINS[i].touchCapable ? 1 : 0);
    j += ",\"level\":" + String(level[i]);
    j += ",\"touchRaw\":" + String(touch[i]);
    j += ",\"moved\":";
    j += moved[i] ? "true" : "false";
    j += ",\"action\":\"" + String(actionName(g_btnAction[HARDWARE_PINS[i].gpio])) + "\"";
    j += "}";
  }
  j += "],\"detectMs\":" + String(detectMs) + "}";

  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, j.c_str(), j.length());
}

// POST /inputmap?pin=N&action=none|photo|video|audio
static esp_err_t inputmap_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  char query[96] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "pin and action are required");
    return ESP_FAIL;
  }

  char pinStr[8] = {0}, action[12] = {0};
  if (httpd_query_key_value(query, "pin", pinStr, sizeof(pinStr)) != ESP_OK ||
      httpd_query_key_value(query, "action", action, sizeof(action)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "pin and action are required");
    return ESP_FAIL;
  }

  const int pin = atoi(pinStr);
  bool known = false;
  for (int i = 0; i < HARDWARE_PIN_COUNT; ++i) if (HARDWARE_PINS[i].gpio == pin) known = true;
  if (!known) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "That pin is not free");
    return ESP_FAIL;
  }

  uint8_t code = BTN_NONE;
  if (strcmp(action, "photo") == 0)      code = BTN_PHOTO;
  else if (strcmp(action, "video") == 0) code = BTN_VIDEO;
  else if (strcmp(action, "audio") == 0) code = BTN_AUDIO;
  else if (strcmp(action, "none") != 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown action");
    return ESP_FAIL;
  }

  g_btnAction[pin] = code;
  saveHardwareConfig();

  String j = "{\"pin\":" + String(pin) + ",\"action\":\"" + String(actionName(code)) + "\"}";
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, j.c_str(), j.length());
}

// GET /i2c?detect=1 -> scan the bus for devices.
// The pins are kept in NVS because a second bus may be wired to D6/D7.
static esp_err_t i2c_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  char query[96] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char v[8] = {0};
    if (httpd_query_key_value(query, "sda", v, sizeof(v)) == ESP_OK) g_i2cSda = atoi(v);
    if (httpd_query_key_value(query, "scl", v, sizeof(v)) == ESP_OK) g_i2cScl = atoi(v);
    if (httpd_query_key_value(query, "save", v, sizeof(v)) == ESP_OK) saveHardwareConfig();
  }

  String j = "{\"sda\":" + String(g_i2cSda) + ",\"scl\":" + String(g_i2cScl) + ",\"found\":[";
  int written = 0;

  Wire.begin(g_i2cSda, g_i2cScl, 100000);
  delay(5);
  for (uint8_t addr = 1; addr < 127; ++addr) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      if (written) j += ",";
      j += "{\"addr\":" + String(addr);
      j += ",\"hex\":\"0x";
      char hex[5];
      snprintf(hex, sizeof(hex), "%02X", addr);
      j += hex;
      j += "\",\"hint\":\"";

      // A few common parts, so the list says something useful.
      const char *hint = "unknown device";
      switch (addr) {
        case 0x3C: case 0x3D: hint = "OLED or LCD display (SSD1306, SH1106)"; break;
        case 0x27: case 0x3F: hint = "port expander (PCF8574)"; break;
        case 0x20: case 0x21: case 0x22: hint = "port expander (MCP23017)"; break;
        case 0x23: hint = "light sensor (BH1750)"; break;
        case 0x29: hint = "light sensor (TSL2591)"; break;
        case 0x40: case 0x41: case 0x44: hint = "INA219 power monitor"; break;
        case 0x48: case 0x49: hint = "ADC (ADS1115)"; break;
        case 0x50: case 0x57: case 0x51: hint = "EEPROM (AT24Cxx)"; break;
        case 0x68: hint = "MPU6050 motion sensor or DS1307 clock"; break;
        case 0x69: hint = "motion sensor (MPU6050 alt address)"; break;
        case 0x76: case 0x77: hint = "BME280 or BMP280 (pressure, humidity)"; break;
        case 0x6B: hint = "accelerometer (QMI8658)"; break;
        default: break;
      }
      j += hint;
      j += "\"}";
      written++;
    }
  }
  Wire.end();
  j += "]";

  // Put the I2C pins back to a safe idle state: the button poller must not see
  // the pull-ups of the bus as a pressed button.
  pinMode(g_i2cSda, INPUT);
  pinMode(g_i2cScl, INPUT);

  j += ",\"count\":" + String(written) + "}";
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, j.c_str(), j.length());
}

// ---------------------------------------------------------------------------
// Hardware page.
// ---------------------------------------------------------------------------
static esp_err_t hardware_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "Hardware", true);

  pageAddStr(R"html(<section class="panel">
    <h2>Battery</h2>
    <p class="sub">The XIAO ESP32-S3 has no battery-sense pin. Add two equal resistors: BAT+ to D0, and D0 to GND. Set the ratio to 2 for equal resistors.</p>
    <div class="stats">
      <div><b id="batPct">--</b><span>Charge</span></div>
      <div><b id="batMv">--</b><span>Battery mV</span></div>
      <div><b id="batState">--</b><span>State</span></div>
      <div><b id="batPinShown">--</b><span>Pin</span></div>
    </div>
    <div class="bar-buttons">
      <button class="primary" onclick="readPower()" title="Measure the battery now">Measure</button>
    </div>
    <div class="grid2">
      <div><label for="batPin">Sense pin</label>
        <select id="batPin" title="Which pin the divider middle is soldered to">
          <option value="1">D0 / GPIO1</option><option value="2">D1 / GPIO2</option>
          <option value="3">D2 / GPIO3</option><option value="4">D3 / GPIO4</option>
        </select></div>
      <div><label for="batRatio">Divider ratio</label>
        <input id="batRatio" type="number" step="0.1" min="1" max="5" value="2.0" title="Battery volts divided by pin volts"></div>
    </div>
    <div class="bar-buttons"><button onclick="savePower()" title="Save the divider pin and ratio">Save battery settings</button></div>
  </section>
  <section class="panel">
    <h2>Buttons and touch pads</h2>
    <p class="sub">Press "Find a press", then press the button within 4 seconds. The pin that moves is the one connected.</p>
    <div class="bar-buttons"><button class="primary" onclick="findPress()" title="Watch the free pins for 4 seconds">Find a press</button></div>
    <div class="list" id="pinList" style="margin-top:10px"></div>
  </section>
  <section class="panel">
    <h2>I2C bus</h2>
    <p class="sub">Finds devices on the bus so you know what is connected. D4 and D5 are the usual pins.</p>
    <div class="bar-buttons"><button onclick="scanI2c()" title="Look for devices on the I2C bus">Scan I2C</button></div>
    <div class="list" id="i2cList" style="margin-top:10px"></div>
  </section>
  <div id="msg" role="status" aria-live="polite"></div>
)html");

  pageAddStr(R"html(<script>
(function(){
  "use strict";
  const ACTIONS = [["none","Not used"],["photo","Take a picture"],["video","Start or stop recording"],["audio","Record 10 s of sound"]];

  window.readPower = async function(){
    try{
      const j = await (await XC.api("/power")).json();
      XC.$("batPct").textContent = j.present ? j.percent + "%" : "--";
      XC.$("batMv").textContent = j.present ? j.mv : "--";
      XC.$("batState").textContent = j.present ? (j.percent > 20 ? "OK" : "Low") : "No monitor";
      XC.$("batPinShown").textContent = "D" + (j.pin - 1);
      XC.$("batPin").value = String(j.pin);
      XC.$("batRatio").value = j.ratio;
      XC.msg(j.present ? "Battery " + j.percent + "% at " + j.mv + " mV."
            : "No divider found on that pin. Check the wiring, or the pin choice.", j.present ? "ok" : "warn");
    }catch(e){ XC.msg("Battery read failed. " + e.message, "err"); }
  };

  window.savePower = async function(){
    const pin = XC.$("batPin").value, ratio = XC.$("batRatio").value;
    try{
      await XC.api("/power?pin=" + pin + "&ratio=" + ratio, {method: "POST"});
      XC.msg("Battery settings saved.", "ok");
      readPower();
    }catch(e){ XC.msg("Save failed. " + e.message, "err"); }
  };

  const renderPins = function(j){
    const list = XC.$("pinList");
    list.innerHTML = j.pins.map(function(p){
      const chosen = ACTIONS.map(function(a){
        return '<option value="' + a[0] + '"' + (a[0] === p.action ? " selected" : "") + '>' + a[1] + '</option>';
      }).join("");
      return '<div class="row"><span>' + p.label + ' <span class="sub" style="margin:0">GPIO' + p.gpio +
             (p.moved ? ' · moved' : '') + (p.touch ? ' · touch' : '') + '</span></span>' +
             '<select onchange="mapPin(' + p.gpio + ', this.value)" title="What this pin does when pressed">' +
             chosen + '</select></div>';
    }).join("");
  };

  window.loadPins = async function(){
    try{
      const j = await (await XC.api("/inputs")).json();
      renderPins(j);
    }catch(e){ XC.msg("Read of the pins failed. " + e.message, "err"); }
  };

  window.findPress = async function(){
    XC.msg("Press the button or the touch pad now…");
    try{
      const j = await (await XC.api("/inputs?detect=4000")).json();
      renderPins(j);
      const hits = j.pins.filter(function(p){ return p.moved; });
      if (!hits.length) XC.msg("No pin moved. Check the wiring, and use a pin to GND or a touch pad.", "warn");
      else XC.msg("Pin " + hits.map(function(p){ return p.label; }).join(", ") + " moved. Choose what it does.", "ok");
    }catch(e){ XC.msg("Detect failed. " + e.message, "err"); }
  };

  window.mapPin = async function(pin, action){
    try{
      await XC.api("/inputmap?pin=" + pin + "&action=" + action, {method: "POST"});
      XC.msg("GPIO" + pin + " now does: " + action + ".", "ok");
    }catch(e){ XC.msg("Save failed. " + e.message, "err"); }
  };

  window.scanI2c = async function(){
    const out = XC.$("i2cList");
    out.innerHTML = '<div class="row"><span>Scanning…</span></div>';
    try{
      const j = await (await XC.api("/i2c?detect=1")).json();
      if (!j.count) out.innerHTML = '<div class="row"><span>No devices found on SDA GPIO' + j.sda + ' / SCL GPIO' + j.scl + '.</span></div>';
      else out.innerHTML = j.found.map(function(d){
        return '<div class="row"><span>' + d.hex + '<br><span class="sub" style="margin:0">' + d.hint + '</span></span></div>';
      }).join("");
      XC.msg(j.count + " I2C device(s) found.", j.count ? "ok" : "warn");
    }catch(e){ out.innerHTML = '<div class="row"><span>Scan failed.</span></div>'; XC.msg("I2C scan failed. " + e.message, "err"); }
  };

  readPower();
  loadPins();
})();
</script>
)html");

  return pageEnd(req, NULL);
}

// Press a configured button or touch pad. Called from loop() every few tens of
// milliseconds; the actions themselves are queued so the poller never blocks.
static void pollHardwareButtons() {
  static uint32_t lastPress[50] = {0};

  for (int i = 0; i < HARDWARE_PIN_COUNT; ++i) {
    const uint8_t pin = HARDWARE_PINS[i].gpio;
    const uint8_t action = g_btnAction[pin];
    if (action == BTN_NONE) continue;

    // The I2C bus owns D4/D5 while a scan or a device is in use.
    if (pin == (uint8_t)g_i2cSda || pin == (uint8_t)g_i2cScl) continue;

    pinMode(pin, INPUT_PULLUP);
    delay(1);
    bool pressed = (digitalRead(pin) == LOW);
    if (!pressed && HARDWARE_PINS[i].touchCapable) {
      const int t = touchRead(pin);
      pressed = (t > 0 && t < 30);   // a finger pulls the reading down
    }
    if (!pressed) continue;

    const uint32_t now = millis();
    if ((uint32_t)(now - lastPress[pin]) < 700) continue;   // debounce and hold-off
    lastPress[pin] = now;

    switch (action) {
      case BTN_PHOTO:
        g_btnPhotoWanted = true;
        Serial.printf("[btn] GPIO%u -> photo\n", pin);
        break;
      case BTN_VIDEO:
        g_recordingEnabled = !g_recordingEnabled;
        Serial.printf("[btn] GPIO%u -> recording %s\n", pin, g_recordingEnabled ? "on" : "off");
        break;
      case BTN_AUDIO:
        if (!g_audioBusy) g_btnAudioWanted = true;
        Serial.printf("[btn] GPIO%u -> audio\n", pin);
        break;
      default: break;
    }
  }
}

// Run the actions that a button queued. Called from loop(): the camera grab is
// short, and the sound recording runs in its own task so the poller and the
// web server are not held for ten seconds.
static void buttonAudioTask(void *arg) {
  (void)arg;
  const int secs = 10;
  const size_t want = (size_t)secs * AUDIO_SAMPLE_RATE * (AUDIO_BITS / 8);

  uint8_t *buf = (uint8_t *)ps_malloc(want);
  if (!buf) { vTaskDelete(NULL); return; }

  g_audioBusy = true;
  size_t got = 0;
  const bool ok = ensureMic() && recordPcm(buf, want, &got);
  g_audioBusy = false;

  if (ok && got && g_sdAvailable && g_currentClipDir[0]) {
    uint8_t header[AUDIO_HEADER_SIZE];
    makeWavHeader(header, (uint32_t)got);
    char path[64];
    snprintf(path, sizeof(path), "%s/audio_%06lu.wav",
             g_currentClipDir, (unsigned long)g_audioCounter++);
    if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
      File f = SD.open(path, FILE_WRITE);
      if (f) { f.write(header, AUDIO_HEADER_SIZE); f.write(buf, got); f.close(); }
      xSemaphoreGive(g_sd_mutex);
    }
    Serial.printf("[btn] audio saved %s (%u bytes)\n", path, (unsigned)got);
  }
  free(buf);
  vTaskDelete(NULL);
}

static void serviceHardwareRequests() {
  if (g_btnPhotoWanted) {
    g_btnPhotoWanted = false;
    if (g_sdAvailable && xSemaphoreTake(g_cam_mutex, portMAX_DELAY) == pdTRUE) {
      camera_fb_t *fb = esp_camera_fb_get();
      if (fb) {
        saveCurrentFrameAsJpg(fb);
        esp_camera_fb_return(fb);
      }
      xSemaphoreGive(g_cam_mutex);
    }
  }
  if (g_btnAudioWanted) {
    g_btnAudioWanted = false;
    if (!g_audioBusy) xTaskCreate(buttonAudioTask, "btn_audio", 4096, NULL, 1, NULL);
  }
}
// ---------------------------------------------------------------------------
// Wi-Fi: network, login, HTTPS certificate. /setup is an alias of this page.
// ---------------------------------------------------------------------------
static esp_err_t wifi_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "Wi-Fi", true);

  pageAddStr(R"html(<section class="panel">
    <h2>This camera</h2>
    <div class="netline" style="border-top:0;padding-top:0;margin-top:0">
      <span id="netmode">--</span><span id="netaddr">--</span>
    </div>
    <p class="sub" id="appass" title="Password for this camera's XiaoCam access point. It is made for this camera only, on first start, and never changes.">Access point password: <span id="appassval">--</span></p>
  </section>

  <section class="panel">
    <h2>Join a network</h2>
    <div class="list" id="list"><div class="row"><span>Scanning…</span></div></div>
    <div class="bar-buttons">
      <button class="ghost" onclick="scan()" title="Search for Wi-Fi networks again">Scan again</button>
    </div>
    <label for="ssid" style="margin-top:12px">Network name</label>
    <input id="ssid" placeholder="Network name" autocomplete="off" autocapitalize="none" autocorrect="off" spellcheck="false">
    <label for="pass">Password</label>
    <input id="pass" type="password" placeholder="Password" autocomplete="off">
    <div class="bar-buttons">
      <button class="primary" onclick="join()" title="Save the network and restart the camera">Save and connect</button>
      <button class="ghost" onclick="forget()" title="Delete the saved network name and password, then restart with the camera's own access point">Forget this network</button>
    </div>
    <p class="sub">Use "Forget this network" when the saved password is wrong: the camera then comes back as the XiaoCam access point at 192.168.4.1.</p>
    <div id="wmsg" class="msgline" role="status" aria-live="polite"></div>
  </section>

  <section class="panel">
    <h2>Device login</h2>
    <p class="sub">When both fields are set, the camera asks for this login. Leave the password empty to remove it.</p>
    <label for="user">User name</label>
    <input id="user" placeholder="User name" autocomplete="username">
    <label for="passw">Password</label>
    <input id="passw" type="password" placeholder="Password" autocomplete="new-password">
    <div class="bar-buttons">
      <button onclick="saveAuth()" title="Save the login for this camera">Save login</button>
    </div>
    <div id="amsg" class="msgline" role="status" aria-live="polite"></div>
  </section>

  <section class="panel">
    <h2>HTTPS certificate</h2>
    <p class="sub">Paste a PEM certificate and its private key to start HTTPS on port 443. Each must be 3000 bytes or less. The camera restarts when you save.</p>
    <label for="cert">Certificate</label>
    <textarea id="cert" placeholder="-----BEGIN CERTIFICATE-----" spellcheck="false"></textarea>
    <label for="key">Private key</label>
    <textarea id="key" placeholder="-----BEGIN PRIVATE KEY-----" spellcheck="false"></textarea>
    <div class="bar-buttons">
      <button onclick="saveCert()" title="Store the certificate and restart">Save certificate</button>
    </div>
    <div id="cmsg" class="msgline" role="status" aria-live="polite"></div>
  </section>

  <div id="msg" role="status" aria-live="polite"></div>
)html");

  pageAddStr(R"html(<script>
(function(){
  "use strict";
  const $ = XC.$;
  function line(text, cls){ return '<div class="row"><span class="' + (cls || "") + '">' + text + "</span></div>"; }
  function esc(s){ return String(s).replace(/&/g,"&amp;").replace(/</g,"&lt;").replace(/>/g,"&gt;").replace(/"/g,"&quot;"); }
  function note(el, text, cls){ const m = $(el); m.className = "msgline " + (cls || ""); m.textContent = text; }

  async function fillNet(){
    try{
      const j = await (await XC.api("/status")).json();
      $("netmode").textContent = j.apMode ? "Access point" : "Wi-Fi";
      $("netaddr").textContent = (j.hostname || "xiaocam.local") + " · " +
        (j.apMode ? "192.168.4.1" : j.ip) + (j.apMode ? "" : " · " + j.rssi + " dBm");
      const apEl = $("appassval");
      if (apEl) apEl.textContent = j.apMode ? (j.apPassword || "--") : "(access point is off)";
    }catch(e){ $("netaddr").textContent = "Status unavailable."; }
  }

  window.scan = async function(){
    const list = $("list");
    list.innerHTML = line("Scanning…", "weak");
    try{
      const nets = await (await XC.api("/scan")).json();
      if (!nets.length){ list.innerHTML = line("No networks found. Move the camera closer and scan again.", "weak"); return; }
      nets.sort(function(a,b){ return b.rssi - a.rssi; });
      list.innerHTML = nets.map(function(n){
        const ch = "ch " + n.ch;
        return '<div class="row"><span>' + (n.lock ? "&#128274; " : "") + esc(n.ssid || "(hidden network)") +
          '</span><span class="weak">' + n.rssi + " dBm · " + ch + "</span>" +
          '<button onclick="pick(this.dataset.ssid)" data-ssid="' + esc(n.ssid || "") + '" title="Use this network">Use</button></div>';
      }).join("");
    }catch(e){ list.innerHTML = line("Scan failed. " + e.message, "weak"); }
  };

  window.pick = function(name){ $("ssid").value = name; $("pass").focus(); };

  window.join = async function(){
    const ssid = $("ssid").value.trim();
    const pass = $("pass").value;
    if (!ssid){ note("wmsg", "Enter a network name.", "err"); return; }
    note("wmsg", "Saving…", "");
    try{
      const r = await fetch("/connect?ssid=" + encodeURIComponent(ssid) + "&pass=" + encodeURIComponent(pass),
                            {credentials: "same-origin"});
      const text = await r.text();
      note("wmsg", text || (r.ok ? "Saved." : "Save failed."), r.ok ? "ok" : "err");
    }catch(e){ note("wmsg", "Saved. The camera is restarting and will join that network.", "ok"); }
  };

  // Delete the stored network. The camera restarts, so a failed request is
  // normal: the connection drops before the answer arrives.
  window.forget = async function(){
    if (!confirm("Delete the saved network? The camera restarts with its own access point at 192.168.4.1.")) return;
    note("wmsg", "Clearing…", "");
    try{
      const r = await fetch("/forget", {credentials: "same-origin"});
      const text = await r.text();
      note("wmsg", text || (r.ok ? "Cleared. The camera is restarting." : "Clear failed."), r.ok ? "ok" : "err");
    }catch(e){ note("wmsg", "Cleared. The camera is restarting with its own access point.", "ok"); }
  };

  window.saveAuth = async function(){
    const user = $("user").value.trim();
    const pass = $("passw").value;
    if (!user){ note("amsg", "Enter a user name.", "err"); return; }
    note("amsg", "Saving…", "");
    try{
      const r = await fetch("/setauth?user=" + encodeURIComponent(user) + "&pass=" + encodeURIComponent(pass),
                            {method: "POST", credentials: "same-origin"});
      const text = await r.text();
      note("amsg", text || (r.ok ? "Saved." : "Save failed."), r.ok ? "ok" : "err");
    }catch(e){ note("amsg", "Save failed. " + e.message, "err"); }
  };

  window.saveCert = async function(){
    const cert = $("cert").value.trim();
    const key = $("key").value.trim();
    if (cert.length < 100 || key.length < 100){ note("cmsg", "Paste both the certificate and the key.", "err"); return; }
    if (cert.length > 3000 || key.length > 3000){ note("cmsg", "Each part must be 3000 bytes or less.", "err"); return; }
    note("cmsg", "Saving…", "");
    try{
      const r = await fetch("/setcert", {method: "POST", credentials: "same-origin",
        headers: {"Content-Type": "application/x-www-form-urlencoded"},
        body: "cert=" + encodeURIComponent(cert) + "&key=" + encodeURIComponent(key)});
      const text = await r.text();
      note("cmsg", text || (r.ok ? "Saved." : "Save failed."), r.ok ? "ok" : "err");
    }catch(e){ note("cmsg", "Saved. The camera is restarting.", "ok"); }
  };

  fillNet(); scan(); setInterval(fillNet, 5000);
})();
</script>
)html");

  return pageEnd(req, NULL);
}

// ---------------------------------------------------------------------------
// Bluetooth (BLE).
// ---------------------------------------------------------------------------
static esp_err_t bluetooth_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "Bluetooth", true);

  pageAddStr(R"html(<section class="panel">
    <h2>Radio</h2>
    <p class="sub" id="blestate">Checking…</p>
    <div class="bar-buttons">
      <button class="primary" onclick="toggleBle(true)" title="Turn the Bluetooth radio on and restart">Turn on</button>
      <button onclick="toggleBle(false)" title="Turn the Bluetooth radio off and restart">Turn off</button>
    </div>
    <div id="bmsg" class="msgline" role="status" aria-live="polite"></div>
  </section>

  <section class="panel">
    <h2>Service 0xA0A0</h2>
    <table>
      <tr><th>Handle</th><th>Use</th><th>Access</th></tr>
      <tr><td><code>0xA0A1</code></td><td>Motion state</td><td>Notify</td></tr>
      <tr><td><code>0xA0A2</code></td><td>Clip state</td><td>Notify</td></tr>
      <tr><td><code>0xA0A3</code></td><td>Capture trigger</td><td>Write</td></tr>
      <tr><td><code>0xA0A4</code></td><td>Device info</td><td>Read</td></tr>
      <tr><td><code>0xA0A5</code></td><td>Wi-Fi name</td><td>Write</td></tr>
      <tr><td><code>0xA0A6</code></td><td>Network state (JSON)</td><td>Read / notify</td></tr>
      <tr><td><code>0xA0A7</code></td><td>Wi-Fi password</td><td>Write</td></tr>
    </table>
    <p class="sub" style="margin-top:10px">The name is <code>XiaoCam</code>. Write any byte to <code>0xA0A3</code> to start a new clip.</p>
  </section>

  <section class="panel">
    <h2>Test without a phone</h2>
    <p class="sub">Start a new clip from this page, the same way the BLE trigger does.</p>
    <div class="bar-buttons">
      <button onclick="newClip()" title="Start a new clip now">Start a new clip</button>
    </div>
    <div id="msg" role="status" aria-live="polite"></div>
  </section>
)html");

  pageAddStr(R"html(<script>
(function(){
  "use strict";
  function note(el, text, cls){ const m = XC.$(el); m.className = "msgline " + (cls || ""); m.textContent = text; }
  async function fill(){
    try{
      const j = await (await XC.api("/status")).json();
      XC.$("blestate").textContent = j.bleEnabled
        ? "Bluetooth is on. The camera advertises as XiaoCam while the radio is enabled."
        : "Bluetooth is off. Turn it on, then restart the camera if it does not appear.";
    }catch(e){ XC.$("blestate").textContent = "Status unavailable."; }
  }
  window.toggleBle = async function(on){
    note("bmsg", "Saving…", "");
    try{
      await XC.api("/settings?bleEnabled=" + (on ? 1 : 0), {method: "POST"});
      note("bmsg", on ? "Bluetooth is set to on. It starts on the next boot." : "Bluetooth is set to off. It stops on the next boot.", "ok");
      fill();
    }catch(e){ note("bmsg", "Could not change it. " + e.message, "err"); }
  };
  window.newClip = async function(){
    try{
      await XC.api("/control?action=newclip");
      XC.msg("Started a new clip.", "ok");
    }catch(e){ XC.msg("Could not start a clip. " + e.message, "err"); }
  };
  fill();
})();
</script>
)html");

  return pageEnd(req, NULL);
}

static esp_err_t status_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  char json[640];  // 512 was enough before the apPassword field; keep headroom
  bool prot = isClipProtected(g_currentClipDir);

  // Battery: the ADC read takes about 30 ms, so cache it for 5 s. A phone app
  // polls /status every couple of seconds and must not pay for it each time.
  static uint32_t s_batMv = 0, s_batAt = 0;
  static uint8_t  s_batPct = 0;
  static bool     s_batOk = false;
  if ((uint32_t)(millis() - s_batAt) > 5000) {
    s_batOk  = readBattery(&s_batMv, &s_batPct);
    s_batAt  = millis();
  }

  // The access-point password is per camera (see loadOrCreateApPassword). It
  // is only sent while the access point is up, so a device that is already on
  // a home network never leaks it. The owner reads it on the Wi-Fi page.
  const char* apPassJson = g_apMode ? loadOrCreateApPassword() : "";
  snprintf(json, sizeof(json),
           "{\"recording\":%s,\"motionEnabled\":%s,\"motionUntil\":%lu,"
           "\"clipIndex\":%u,\"clipDir\":\"%s\",\"protected\":%s,\"frames\":%lu,\"maxClips\":%u,\"motionThreshold\":%lu,\"sdAvailable\":%s,"
           "\"hostname\":\"xiaocam.local\",\"bleEnabled\":%s,\"https\":%s,"
           "\"apMode\":%s,\"rssi\":%d,\"battery\":%u,\"batteryMv\":%lu,\"power\":%s,"
           "\"ip\":\"%s\",\"apPassword\":\"%s\"}",
           g_recordingEnabled ? "true" : "false",
           g_motionEnabled ? "true" : "false",
           (unsigned long)g_motionActiveUntil,
           (unsigned)g_currentClipIndex,
           g_currentClipDir,
           prot ? "true" : "false",
           (unsigned long)g_frameCounter,
           (unsigned)MAX_CLIPS,
           (unsigned long)MOTION_THRESHOLD,
           g_sdAvailable ? "true" : "false",
           g_bleEnabled ? "true" : "false",
           g_httpsActive ? "true" : "false",
           g_apMode ? "true" : "false",
           g_apMode ? 0 : WiFi.RSSI(),
           (unsigned)s_batPct,
           (unsigned long)s_batMv,
           s_batOk ? "true" : "false",
           g_apMode ? WiFi.softAPIP().toString().c_str() : WiFi.localIP().toString().c_str(),
           apPassJson);

  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t control_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  char buf[128] = {0};
  size_t len = httpd_req_get_url_query_len(req) + 1;

  if (len > 1 && len < sizeof(buf)) {
    httpd_req_get_url_query_str(req, buf, len);

    // CameraWebServer-style single-value setter: /control?var=<name>&val=<n>
    // Covers every image control plus framesize/quality indices.
    char var[32] = {0};
    char val[16] = {0};
    if (httpd_query_key_value(buf, "var", var, sizeof(var)) == ESP_OK &&
        httpd_query_key_value(buf, "val", val, sizeof(val)) == ESP_OK) {
      if (!setSensorVar(var, atol(val))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unknown var");
        return ESP_FAIL;
      }
      if (xSemaphoreTake(g_cam_mutex, portMAX_DELAY) == pdTRUE) {
        restoreJpegModeLocked();
        xSemaphoreGive(g_cam_mutex);
      }
      saveAppSettingsToNVS();
      httpd_resp_set_type(req, "text/plain");
      return httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
    }

    char action[32] = {0};
    if (httpd_query_key_value(buf, "action", action, sizeof(action)) == ESP_OK) {
      if (strcmp(action, "toggle") == 0) {
        g_recordingEnabled = !g_recordingEnabled;
        Serial.printf("Recording toggled: %s\n", g_recordingEnabled ? "ON" : "OFF");
      } else if (strcmp(action, "protect") == 0) {
        if (g_sdAvailable && g_currentClipDir[0]) {
          String p = String(g_currentClipDir) + "/PROTECT";
          if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
            File f = SD.open(p.c_str(), FILE_WRITE);
            if (f) f.close();
            xSemaphoreGive(g_sd_mutex);
          }
          // Don't crash if protect fails; it's non-critical
          Serial.printf("Protected clip: %s\n", g_currentClipDir);
        } else {
          Serial.println("Protect ignored: no SD card");
        }
      } else if (strcmp(action, "motion_toggle") == 0) {
        g_motionEnabled = !g_motionEnabled;
        // Persist the new value, like the settings page does. Without this the
        // toggle only lived in RAM: loadAppSettingsFromNVS() on the next boot
        // restored the old stored value (default true, or false if the
        // settings page had last saved motion off), so a motion toggle via
        // /control appeared to work and then silently reverted on reboot.
        // saveAppSettingsToNVS() rewrites the whole settings block from the
        // current in-memory values (namespace "xicamcfg", key "motionEnabled"
        // -- the same key loadAppSettingsFromNVS reads). That is safe here:
        // every other value it writes (resolution, quality, threshold index,
        // frame interval, BLE, snapshot, clip length, sensor blob) is taken
        // from the live globals, so nothing is reset. In particular the
        // runtime-only "motion_threshold" action sets MOTION_THRESHOLD but
        // not g_motionThreshIndex, so the stored threshold index is written
        // back unchanged. Note "toggle" (recording on/off) above is
        // deliberately NOT saved: g_recordingEnabled has no NVS key and is a
        // session-only state that always starts enabled after boot.
        saveAppSettingsToNVS();
        Serial.printf("Motion toggled: %s\n", g_motionEnabled ? "ON" : "OFF");
      } else if (strcmp(action, "newclip") == 0) {
        // Same action the BLE capture trigger performs.
        uint8_t nextIdx = (uint8_t)((g_currentClipIndex + 1) % MAX_CLIPS);
        bool started = startNewClip(nextIdx);
        Serial.printf("New clip requested: %s\n", started ? g_currentClipDir : "failed");
      } else if (strcmp(action, "motion_threshold") == 0) {
        char v[16] = {0};
        if (httpd_query_key_value(buf, "value", v, sizeof(v)) == ESP_OK) {
          uint32_t nv = (uint32_t)atoi(v);
          if (nv < 1) nv = 1;
          if (nv > 80) nv = 80;
          MOTION_THRESHOLD = nv;
          Serial.printf("Motion threshold set: %lu\n", (unsigned long)MOTION_THRESHOLD);
        }
      }
    }
  }

  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t file_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  if (!g_sdAvailable) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No SD card");
    return ESP_FAIL;
  }
  // /file?path=/rec_000/frame_000001.jpg
  char query[160] = {0};
  size_t qlen = httpd_req_get_url_query_len(req) + 1;
  if (qlen < 2 || qlen >= sizeof(query)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing query");
    return ESP_FAIL;
  }

  httpd_req_get_url_query_str(req, query, qlen);

  char path[140] = {0};
  if (httpd_query_key_value(query, "path", path, sizeof(path)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing path");
    return ESP_FAIL;
  }

  // Only ever serve files inside a clip directory (blocks "../" traversal).
  // Accept "rec_000/..." as well as "/rec_000/...": the clips page builds
  // paths without the leading slash, so the Open links must work as sent.
  if (strncmp(path, "rec_", 4) != 0 && strncmp(path, "/rec_", 5) != 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    return ESP_FAIL;
  }
  if (strstr(path, "..") != NULL) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    return ESP_FAIL;
  }
  char sdPath[144];
  if (path[0] == '/') {
    strncpy(sdPath, path, sizeof(sdPath) - 1);
    sdPath[sizeof(sdPath) - 1] = '\0';
  } else {
    snprintf(sdPath, sizeof(sdPath), "/%s", path);
  }

  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) != pdTRUE) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy");
    return ESP_FAIL;
  }
  bool exists = SD.exists(sdPath);
  File f;
  if (exists) f = SD.open(sdPath, FILE_READ);
  xSemaphoreGive(g_sd_mutex);

  if (!exists) {
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    return ESP_FAIL;
  }

  if (!f) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Open failed");
    return ESP_FAIL;
  }

  httpd_resp_set_type(req, "image/jpeg");

  // Send in one call from a PSRAM buffer. Chunked sending stalls on this
  // board; one send with a known length always completes.
  const uint32_t size = (uint32_t)f.size();
  uint8_t* buf = (uint8_t*)ps_malloc(size ? size : 1);
  if (!buf) {
    if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) { f.close(); xSemaphoreGive(g_sd_mutex); }
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Not enough memory");
    return ESP_FAIL;
  }
  uint32_t got = 0;
  bool ok = true;
  while (got < size) {
    int n = 0;
    if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) != pdTRUE) { ok = false; break; }
    n = f.read(buf + got, size - got);
    xSemaphoreGive(g_sd_mutex);
    if (n <= 0) { ok = false; break; }
    got += (uint32_t)n;
  }
  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) { f.close(); xSemaphoreGive(g_sd_mutex); }
  if (!ok || got != size) {
    free(buf);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Read failed");
    return ESP_FAIL;
  }
  const esp_err_t sent = httpd_resp_send(req, (const char*)buf, size);
  free(buf);
  return sent;
}

static esp_err_t download_handler(httpd_req_t* req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  // /download?clip=current OR /download?clip=/rec_000
  if (!g_sdAvailable) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No SD card");
    return ESP_FAIL;
  }
  char query[96] = {0};
  size_t qlen = httpd_req_get_url_query_len(req) + 1;

  String clipDir;

  if (qlen > 1 && qlen < sizeof(query)) {
    httpd_req_get_url_query_str(req, query, qlen);
    char clip[40] = {0};
    if (httpd_query_key_value(query, "clip", clip, sizeof(clip)) == ESP_OK) {
      if (strcmp(clip, "current") == 0) {
        clipDir = String(g_currentClipDir);
      } else {
        clipDir = String(clip);
      }
    }
  }

  if (clipDir.length() == 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing clip");
    return ESP_FAIL;
  }

  // Accept "rec_000" too: the clips page builds the download link that way.
  if (!clipDir.startsWith("rec_") && !clipDir.startsWith("/rec_")) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid clip");
    return ESP_FAIL;
  }
  if (clipDir.indexOf("..") >= 0 || clipDir.indexOf('/') != clipDir.lastIndexOf('/')) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid clip");
    return ESP_FAIL;
  }
  if (!clipDir.startsWith("/")) clipDir = "/" + clipDir;   // one plain form inside

  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) != pdTRUE) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy");
    return ESP_FAIL;
  }
  bool clipExists = SD.exists(clipDir.c_str());
  xSemaphoreGive(g_sd_mutex);

  if (!clipExists) {
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Clip not found");
    return ESP_FAIL;
  }

  uint64_t need = 0;
  if (!tarClipSize(clipDir.c_str(), &need)) {
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "This clip has no frames yet");
    return ESP_FAIL;
  }
  need += 512;   // one spare header, in case a frame lands during the copy
  if (need > TAR_MAX_BYTES) {
    httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE,
                        "This clip is too big for one download. Use a shorter clip length.");
    return ESP_FAIL;
  }

  uint8_t* tar = (uint8_t*)ps_malloc((size_t)need);
  if (!tar) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Not enough memory");
    return ESP_FAIL;
  }
  const size_t len = tarBuildClip(clipDir.c_str(), tar, (size_t)need);
  if (len == 0) {
    free(tar);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "The archive could not be built. Stop recording and try again.");
    return ESP_FAIL;
  }

  // One send with a known length: the browser shows a size and the download
  // cannot end early, which chunked sending did here.
  String fname = clipDir.substring(1) + ".tar";   // "rec_000.tar"
  String disp = "attachment; filename=\"" + fname + "\"";
  httpd_resp_set_type(req, "application/x-tar");
  httpd_resp_set_hdr(req, "Content-Disposition", disp.c_str());
  const esp_err_t sent = httpd_resp_send(req, (const char*)tar, len);
  free(tar);
  Serial.printf("[sd] sent %s, %u bytes\n", fname.c_str(), (unsigned)len);
  return sent;
}

// GET /clips -> browse the clip folders on the SD card.
// Uses the same dark panel + amber look as the main page so the two screens
// read as one product.
// GET /clips -> browse the clip folders on the SD card.
static esp_err_t clips_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  pageBegin(req, "Clips", true);

  if (!g_sdAvailable) {
    pageAddStr(R"html(<section class="panel">
      <p class="sub" style="margin:0"><b style="color:var(--ink)">No microSD card found.</b><br>
      Insert a card and press the button below. A card of 64 GB or more arrives
      as exFAT, which the camera cannot read, so it says "no card" until it is
      formatted. Live view and settings still work without a card.</p>
      <div class="bar-buttons">
        <button class="primary" onclick="formatCard()" title="Erase the card and make a fresh FAT32 filesystem on it">Format the card</button>
      </div>
      <div id="fmsg" class="msgline" role="status" aria-live="polite"></div>
    </section>
    <nav class="links"><a href="/">Home</a><a href="/live">Live view</a></nav>
    )html");
    pageAddStr(R"html(<script>
(function(){
  "use strict";
  window.formatCard = async function(){
    if (!confirm("Erase the card and make a fresh FAT32 filesystem? Everything on the card is lost.")) return;
    XC.msg("Formatting… this takes a few seconds.");
    try{
      const r = await fetch("/formatcard", {method:"POST", credentials:"same-origin"});
      const text = await r.text();
      XC.msg(text || (r.ok ? "Card formatted." : "Format failed."), r.ok ? "ok" : "err");
      if (r.ok) setTimeout(function(){ location.reload(); }, 1200);
    }catch(e){ XC.msg("Format failed. " + e.message, "err"); }
  };
})();
</script>
)html");
    return pageEnd(req, NULL);
  }

  // Free space, so the owner knows when to clear clips.
  String html;
  html.reserve(4000);
  {
    uint64_t sdTotal = 0, sdUsed = 0;
    if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
      sdTotal = SD.totalBytes();
      sdUsed  = SD.usedBytes();
      xSemaphoreGive(g_sd_mutex);
    }
    char stor[96];
    snprintf(stor, sizeof(stor), "%llu MB free of %llu MB",
             (unsigned long long)((sdTotal - sdUsed) / (1024ULL * 1024ULL)),
             (unsigned long long)(sdTotal / (1024ULL * 1024ULL)));
    html += "<section class=\"panel\"><h2>Storage</h2><p class=\"sub\" style=\"margin:0\">";
    html += stor;
    html += "</p></section>";
  }

  bool anyClip = false;

  for (uint8_t i = 0; i < MAX_CLIPS; i++) {
    char dirName[16];
    makeClipDirName(i, dirName, sizeof(dirName));

    bool exists = false;
    bool prot = false;
    File dir;
    if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
      exists = SD.exists(dirName);
      prot = isClipProtectedUnlocked(dirName);
      if (exists) dir = SD.open(dirName);
      xSemaphoreGive(g_sd_mutex);
    }
    if (!exists) continue;
    anyClip = true;

    int frameCount = 0;
    if (dir && dir.isDirectory()) {
      if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
        File e;
        while ((e = dir.openNextFile())) {
          bool isDir = e.isDirectory();
          String nm = e.name();
          e.close();
          if (!isDir && nm.endsWith(".jpg")) frameCount++;
        }
        dir.rewindDirectory();
        xSemaphoreGive(g_sd_mutex);
      }
    }

    html += "<section class=\"panel\">";
    html += "<h2>Clip ";
    html += dirName;
    if (prot) html += " <span>Protected</span>";
    html += "</h2>";
    html += "<p class=\"sub\">";
    html += String(frameCount);
    html += (frameCount == 1) ? " frame" : " frames";
    html += "</p>";
    html += "<div class=\"bar-buttons\"><a class=\"btnlink\" href=\"/download?clip=";
    html += dirName;
    html += "\" title=\"Download this clip as a .tar archive\">Download clip</a></div>";

    if (frameCount > 0 && dir && dir.isDirectory()) {
      html += "<div class=\"list\" style=\"margin-top:12px\">";
      int shown = 0;
      if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
        File e;
        while (shown < 6 && (e = dir.openNextFile())) {
          bool isDir = e.isDirectory();
          String nm = e.name();
          e.close();
          // Frames and audio recordings both live in the clip folder.
          if (isDir || !(nm.endsWith(".jpg") || nm.endsWith(".wav"))) continue;
          String full = String(dirName) + "/" + nm;
          html += "<div class=\"row\"><span>";
          html += nm;
          html += "</span><a class=\"btnlink\" style=\"min-height:36px;padding:0 12px\" href=\"/file?path=";
          html += full;
          html += "\" target=\"_blank\" title=\"Open this frame\">Open</a></div>";
          shown++;
        }
        dir.rewindDirectory();
        xSemaphoreGive(g_sd_mutex);
      }
      html += "</div>";
      if (frameCount > shown) {
        html += "<p class=\"sub\" style=\"margin:8px 0 0\">Showing the first 6 of ";
        html += String(frameCount);
        html += " frames.</p>";
      }
    }

    if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
      if (dir) dir.close();
      xSemaphoreGive(g_sd_mutex);
    }
    html += "</section>";
  }

  if (!anyClip) {
    html += "<section class=\"panel\"><p class=\"sub\" style=\"margin:0\"><b style=\"color:var(--ink)\">No clips yet.</b><br>";
    html += "Recording starts a new clip folder when something moves. Open the live view and press Record to try it now.</p></section>";
  }

  pageAddStr(html.c_str());
  return pageEnd(req, NULL);
}

static esp_err_t stream_handler(httpd_req_t *req) {
  static const char* _STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=frame";
  static const char* _STREAM_BOUNDARY = "\r\n--frame\r\n";
  static const char* _STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

  httpd_resp_set_type(req, _STREAM_CONTENT_TYPE);

  char partBuf[64];

  while (true) {
    // Hold the camera mutex only for the grab itself: sending over the socket
    // can take many ticks and must not starve recording or motion detection.
    camera_fb_t* fb = NULL;
    if (xSemaphoreTake(g_cam_mutex, portMAX_DELAY) == pdTRUE) {
      fb = esp_camera_fb_get();
      xSemaphoreGive(g_cam_mutex);
    }

    if (!fb) {
      // Capture failed; back off instead of killing the stream.
      vTaskDelay(10);
      continue;
    }

    size_t hlen = (size_t)snprintf(partBuf, sizeof(partBuf), _STREAM_PART, (unsigned)fb->len);

    bool ok = (httpd_resp_send_chunk(req, _STREAM_BOUNDARY, strlen(_STREAM_BOUNDARY)) == ESP_OK) &&
              (httpd_resp_send_chunk(req, partBuf, hlen) == ESP_OK) &&
              (httpd_resp_send_chunk(req, (const char*)fb->buf, fb->len) == ESP_OK);

    esp_camera_fb_return(fb);

    // Client disconnected: stop here instead of looping forever on a dead
    // socket and burning CPU / leaking the connection.
    if (!ok) break;

    vTaskDelay(1);
  }

  return ESP_OK;
}

// =========================
// Wi-Fi provisioning page (/setup, /scan, /connect)
// =========================
static void urlDecode(char* dst, size_t dstLen, const char* src) {
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  size_t o = 0;
  for (size_t i = 0; src[i] && o + 1 < dstLen; ++i) {
    if (src[i] == '+') {
      dst[o++] = ' ';
    } else if (src[i] == '%' && hex(src[i + 1]) >= 0 && hex(src[i + 2]) >= 0) {
      dst[o++] = (char)((hex(src[i + 1]) << 4) | hex(src[i + 2]));
      i += 2;
    } else {
      dst[o++] = src[i];
    }
  }
  dst[o] = 0;
}

// /setup is kept as an alias of the Wi-Fi page so old links keep working.
static esp_err_t setup_handler(httpd_req_t *req) {
  return wifi_handler(req);
}

static esp_err_t setauth_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  char query[256] = {0};
  char userEnc[100] = {0}, passEnc[200] = {0};
  char user[64] = {0}, pass[128] = {0};

  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "user", userEnc, sizeof(userEnc)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing user");
    return ESP_FAIL;
  }
  if (httpd_query_key_value(query, "pass", passEnc, sizeof(passEnc)) != ESP_OK) {
    passEnc[0] = 0;
  }

  urlDecode(user, sizeof(user), userEnc);
  urlDecode(pass, sizeof(pass), passEnc);

  if (user[0] == 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty user");
    return ESP_FAIL;
  }

  // The login is read back into 64-byte buffers (loadAuthFromNVS), so a name
  // or password of 64 characters or more would be cut short on every later
  // login and lock the owner out. Refuse it here instead: nothing is saved,
  // and the message says the limit. (A value already stored long by an older
  // build still truncates on read; that older lock-out can only be cleared
  // by erasing NVS, which this handler does not do.)
  if (strlen(user) > 63) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                        "Login name is too long (63 characters maximum)");
    return ESP_FAIL;
  }
  if (strlen(pass) > 63) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                        "Login password is too long (63 characters maximum)");
    return ESP_FAIL;
  }

  saveAuthToNVS(user, pass);

  httpd_resp_set_type(req, "text/plain");
  if (pass[0] == 0) {
    return httpd_resp_send(req, "Login cleared. The device is open on this network.", HTTPD_RESP_USE_STRLEN);
  }
  return httpd_resp_send(req, "Login saved. Reload the page and sign in.", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t scan_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  // Scanning needs the STA interface, so hop to AP+STA just for the sweep and
  // return to pure AP afterwards.
  // Scanning needs the STA interface. Only promote to AP+STA when we are not
  // already connected as a station, and never leave the STA link down.
  const bool staUp = (WiFi.status() == WL_CONNECTED);
  if (!staUp) {
    WiFi.mode(WIFI_AP_STA);
    delay(50);
  }

  WiFi.scanDelete();
  int n = WiFi.scanNetworks(/*async=*/false, /*show_hidden=*/true);

  String json = "[";
  for (int i = 0; i < n; ++i) {
    String name = WiFi.SSID(i);
    name.replace("\\", "\\\\");
    name.replace("\"", "\\\"");
    const bool locked = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
    if (i) json += ",";
    json += "{\"ssid\":\"" + name + "\"";
    json += ",\"rssi\":" + String(WiFi.RSSI(i));
    json += ",\"ch\":" + String(WiFi.channel(i));
    json += ",\"auth\":" + String((int)WiFi.encryptionType(i));
    json += ",\"lock\":";
    json += locked ? "true" : "false";
    json += "}";
  }
  json += "]";

  WiFi.scanDelete();  // free the scan result buffer

  if (!staUp) {
    WiFi.mode(WIFI_AP);   // back to a quiet AP; scan data is already copied
  }

  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, json.c_str(), json.length());
}

static esp_err_t connect_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  // Sizes follow the protocol limits, because every byte here comes out of the
  // 4 KB web server stack: a name is 32 bytes and a password 63, and each is at
  // most three times longer after URL encoding.
  char query[400] = {0};
  char ssidEnc[140] = {0}, passEnc[220] = {0};
  char ssid[40] = {0}, pass[72] = {0};

  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "ssid", ssidEnc, sizeof(ssidEnc)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid");
    return ESP_FAIL;
  }
  if (httpd_query_key_value(query, "pass", passEnc, sizeof(passEnc)) != ESP_OK) {
    passEnc[0] = 0;   // open network
  }

  urlDecode(ssid, sizeof(ssid), ssidEnc);
  urlDecode(pass, sizeof(pass), passEnc);

  if (ssid[0] == 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty ssid");
    return ESP_FAIL;
  }

  Preferences prefs;
  if (prefs.begin("wificfg", false)) {
    prefs.putString("ssid", ssid);
    prefs.putString("pass", pass);
    prefs.end();
  } else {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "nvs open failed");
    return ESP_FAIL;
  }

  Serial.printf("[setup] saved SSID '%s' (%u-char password), rebooting\n",
                ssid, (unsigned)strlen(pass));

  httpd_resp_set_type(req, "text/plain");
  httpd_resp_sendstr(req, "Saved. Rebooting and joining that network...");
  vTaskDelay(pdMS_TO_TICKS(1200));
  ESP.restart();
  return ESP_OK;
}

// POST /formatcard -> erase the card and make a fresh FAT32 filesystem.
//
// A new card of 64 GB or more arrives as exFAT, which this board cannot read,
// so the camera reports "no card" and recording stays off. Without this action
// the only fix is to take the card out and format it on a computer. The work is
// done by the SD library: it runs f_mkfs when the mount fails, which is exactly
// that case. Everything on the card is lost, so the page asks first.
static esp_err_t format_card_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  Serial.println("[sd] format requested; erasing the card");

  // Stop the recorder from touching the card while it is rebuilt.
  const bool hadCard = g_sdAvailable;
  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) != pdTRUE) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Card is busy");
    return ESP_FAIL;
  }
  // End the earlier attempt in both cases. After a failed mount at boot the
  // card is still marked as started, and a second begin() then does nothing.
  (void)hadCard;
  SD.end();
  g_sdAvailable = false;
  const bool ok = SD.begin(SD_CS, SPI, 4000000, "/sd", 5, /*format_if_empty=*/true);
  const uint64_t mb = ok ? SD.cardSize() / (1024ULL * 1024ULL) : 0;
  if (ok) SD.end();          // mount again in the normal way below
  xSemaphoreGive(g_sd_mutex);

  if (!ok) {
    Serial.println("[sd] format failed");
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "The card did not answer. Check that it is pushed in, then try again.");
    return ESP_FAIL;
  }

  // Mount the fresh filesystem and make the first clip folder.
  bool mounted = false;
  if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
    mounted = SD.begin(SD_CS, SPI, 4000000, "/sd", 5);
    xSemaphoreGive(g_sd_mutex);
  }
  g_sdAvailable = mounted;
  if (!mounted) {
    Serial.println("[sd] the card formatted but did not mount again; reboot");
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "The card was formatted but did not mount. Restart the camera.");
    return ESP_FAIL;
  }

  startNewClip(0);
  Serial.printf("[sd] card formatted: %llu MB, recording enabled\n", (unsigned long long)mb);

  char msg[96];
  snprintf(msg, sizeof(msg), "Card formatted: %llu MB. Recording is on.", (unsigned long long)mb);
  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_send(req, msg, HTTPD_RESP_USE_STRLEN);
}

// GET /forget  -> delete the network name and password, then restart.
// The camera comes back as the setup access point only. This is the way out of
// a wrong password that is stored on the device: without it the camera keeps
// retrying the same details on every boot and there is no way to fix them from
// the web page, because the page is only reachable on the network it cannot
// join. The response is sent before the restart so the browser sees a message.
static esp_err_t forget_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  Preferences prefs;
  if (prefs.begin("wificfg", false)) {
    prefs.clear();   // drops every key in the namespace: ssid and pass
    prefs.end();
  } else {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "nvs open failed");
    return ESP_FAIL;
  }

  Serial.println("[setup] saved network cleared, rebooting to the access point");
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_sendstr(req, "Network cleared. The camera restarts with its own access point.");
  vTaskDelay(pdMS_TO_TICKS(1200));
  ESP.restart();
  return ESP_OK;
}

// Server certificate stored in NVS; populated at first boot or via setup page
// static const uint8_t XIAO_SERVER_CERT[] = {...};
static const size_t XIAO_SERVER_CERT_LEN = 0;  // length filled from NVS at runtime

// Server private key stored in NVS; populated at first boot or via setup page
// static const uint8_t XIAO_SERVER_KEY[] = {...};
static const size_t XIAO_SERVER_KEY_LEN = 0;  // length filled from NVS at runtime

// POST /setcert  (application/x-www-form-urlencoded: cert=<PEM>&key=<PEM>)
// Stores a certificate and key in NVS, then restarts so the HTTPS server can
// use them. The body is read into static buffers because 8 KB will not fit on
// an httpd handler stack (4 KB by default).
static esp_err_t setcert_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  // 9 KB holds two 3000-byte PEM blocks after URL encoding (3 bytes per
  // character worst case) plus the field names.
  static char body[9216];

  int remaining = req->content_len;
  if (remaining <= 0 || remaining >= (int)sizeof(body)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body missing or too large");
    return ESP_FAIL;
  }

  size_t total = 0;
  while (remaining > 0) {
    int got = httpd_req_recv(req, body + total, remaining);
    if (got <= 0) {
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Read failed");
      return ESP_FAIL;
    }
    total += (size_t)got;
    remaining -= got;
  }
  body[total] = '\0';

  // Both fields are URL-encoded. Cut each one at its '&' and decode it in
  // place, which avoids a second large buffer.
  char* certField = strstr(body, "cert=");
  char* keyField  = strstr(body, "key=");
  if (!certField || !keyField) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "cert and key are required");
    return ESP_FAIL;
  }
  certField += 5;
  keyField  += 4;
  {
    char* amp = strchr(certField, '&');
    if (amp) *amp = '\0';
    amp = strchr(keyField, '&');
    if (amp) *amp = '\0';
  }

  // Decode in place: the decoded text is never longer than the encoded text,
  // so this saves two more large buffers.
  urlDecode(certField, strlen(certField) + 1, certField);
  urlDecode(keyField, strlen(keyField) + 1, keyField);

  if (!strstr(certField, "BEGIN CERTIFICATE")) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Certificate is not a PEM certificate");
    return ESP_FAIL;
  }
  if (!strstr(keyField, "PRIVATE KEY")) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Key is not a PEM private key");
    return ESP_FAIL;
  }

  if (!saveTLSToNVS(certField, strlen(certField), keyField, strlen(keyField))) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                        "Certificate or key is larger than 3000 bytes");
    return ESP_FAIL;
  }

  Serial.println("[tls] certificate and key stored; restarting for HTTPS");
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_sendstr(req, "Saved. The camera is restarting; HTTPS will start on port 443.");
  vTaskDelay(pdMS_TO_TICKS(1200));
  ESP.restart();
  return ESP_OK;
}

// Register every route on a given server instance. Each httpd instance keeps
// its own URI table, so this must run for the HTTP *and* the HTTPS server.

static void saveAppSettingsToNVS();

static esp_err_t settings_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;
  char buf[1024] = {0};
  // Parse query parameters from the URL
  if (httpd_req_get_url_query_str(req, buf, sizeof(buf)) == ESP_OK) {
    // Parse individual parameters
    char value[64] = {0};

    // Motion enabled (0/1)
    if (httpd_query_key_value(buf, "motionEnabled", value, sizeof(value)) == ESP_OK) {
      g_motionEnabled = (atoi(value) != 0);
    }

    // Resolution index (0 up to what the fitted sensor supports)
    if (httpd_query_key_value(buf, "resolutionIndex", value, sizeof(value)) == ESP_OK) {
      int idx = atoi(value);
      if (idx >= 0 && idx <= (int)sensorMaxResIndex()) g_resolutionIndex = (uint8_t)idx;
    }

    // Quality index (0-8, maps to 10-63)
    if (httpd_query_key_value(buf, "qualityIndex", value, sizeof(value)) == ESP_OK) {
      int idx = atoi(value);
      if (idx >= 0 && idx <= 8) g_qualityIndex = (uint8_t)idx;
    }

    // Motion threshold index (0-8, maps to CAMERA_MOTION_THRESHOLD_OPTIONS)
    if (httpd_query_key_value(buf, "motionThreshIndex", value, sizeof(value)) == ESP_OK) {
      int idx = atoi(value);
      if (idx >= 0 && idx <= 8) {
        g_motionThreshIndex = (uint8_t)idx;
        // Update motion detection threshold
        MOTION_THRESHOLD = CAMERA_MOTION_THRESHOLD_OPTIONS[g_motionThreshIndex];
      }
    }

    // Frame interval (10-5000 ms)
    if (httpd_query_key_value(buf, "frameIntervalMs", value, sizeof(value)) == ESP_OK) {
      int ms = atoi(value);
      if (ms >= 10 && ms <= 5000) {
        g_frameIntervalMs = (uint16_t)ms;
      }
    }

    // BLE enabled (0/1)
    if (httpd_query_key_value(buf, "bleEnabled", value, sizeof(value)) == ESP_OK) {
      g_bleEnabled = (atoi(value) != 0);
      // Can disable/enable BLE advertising here if needed
    }

    // Snapshot save enabled (0/1)
    if (httpd_query_key_value(buf, "snapshotSave", value, sizeof(value)) == ESP_OK) {
      g_snapshotSaveEnabled = (atoi(value) != 0);
    }

    // Clip length in seconds (10-3600)
    if (httpd_query_key_value(buf, "clipSeconds", value, sizeof(value)) == ESP_OK) {
      int secs = atoi(value);
      if (secs >= 10 && secs <= 3600) g_clipDurationSec = (uint16_t)secs;
    }

    // Apply everything to the sensor in one pass, then persist.
    if (xSemaphoreTake(g_cam_mutex, portMAX_DELAY) == pdTRUE) {
      restoreJpegModeLocked();
      xSemaphoreGive(g_cam_mutex);
    }

    // Save all settings to NVS
    saveAppSettingsToNVS();
    
    httpd_resp_set_type(req, "application/json");
    const char resp[] = "{\"status\":\"ok\"}";
    httpd_resp_send(req, resp, sizeof(resp) - 1);
  } else {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No query");
  }
  return ESP_OK;
}

// Save all app settings to NVS
static void saveAppSettingsToNVS() {
  Preferences prefs;
  prefs.begin("xicamcfg", false);
  prefs.putBool("motionEnabled", g_motionEnabled);
  prefs.putUChar("resolutionIndex", g_resolutionIndex);
  prefs.putUChar("qualityIndex", g_qualityIndex);
  // NVS keys are limited to 15 characters. Keep them short: "motionThreshIndex"
  // (17) and "snapshotSaveEnabled" (20) were silently rejected by NVS, which is
  // why those two settings came back as defaults after every reboot.
  prefs.putUChar("motionThresh", g_motionThreshIndex);
  prefs.putUShort("frameIntervalMs", g_frameIntervalMs);
  prefs.putBool("bleEnabled", g_bleEnabled);
  prefs.putBool("snapSave", g_snapshotSaveEnabled);
  prefs.putUShort("clipSecs", g_clipDurationSec);
  prefs.putUChar("resVer", 2);  // current resolution-list version

  SensorBlob blob;
  blob.magic = SENSOR_BLOB_MAGIC;
  blob.s     = g_sensor;
  prefs.putBytes("sensor", &blob, sizeof(blob));

  prefs.end();
}

// Load all app settings from NVS
static void loadAppSettingsFromNVS() {
  Preferences prefs;
  prefs.begin("xicamcfg", true);  // read-only
  g_motionEnabled = prefs.getBool("motionEnabled", true);

  // Resolution list version 1 used a different order (0 = UXGA 2048x1536 ...
  // 8 = QQVGA). Map those onto the new ascending list so an update keeps the
  // same picture size instead of jumping to a random one.
  static const uint8_t OLD_TO_NEW_RES[9] = { 9, 8, 6, 5, 4, 3, 1, 2, 0 };
  g_resolutionIndex = prefs.getUChar("resolutionIndex", 3);
  if (prefs.getUChar("resVer", 1) < 2) {
    g_resolutionIndex = (g_resolutionIndex < 9) ? OLD_TO_NEW_RES[g_resolutionIndex] : 3;
  }
  if (g_resolutionIndex >= CAMERA_RES_COUNT) g_resolutionIndex = 3;
  g_qualityIndex = prefs.getUChar("qualityIndex", 3);
  if (g_qualityIndex > 8) g_qualityIndex = 3;
  g_motionThreshIndex = prefs.getUChar("motionThresh", 3);
  if (g_motionThreshIndex > 8) g_motionThreshIndex = 3;
  g_frameIntervalMs = prefs.getUShort("frameIntervalMs", 100);
  if (g_frameIntervalMs < 10 || g_frameIntervalMs > 5000) g_frameIntervalMs = 100;
  g_bleEnabled = prefs.getBool("bleEnabled", true);
  g_snapshotSaveEnabled = prefs.getBool("snapSave", true);
  g_clipDurationSec = prefs.getUShort("clipSecs", 60);
  if (g_clipDurationSec < 10 || g_clipDurationSec > 3600) g_clipDurationSec = 60;

  // Only adopt the stored tuning block when it matches this build's layout;
  // otherwise keep the struct defaults.
  SensorBlob blob;
  g_haveStoredTuning = (prefs.getBytesLength("sensor") == sizeof(blob) &&
                        prefs.getBytes("sensor", &blob, sizeof(blob)) == sizeof(blob) &&
                        blob.magic == SENSOR_BLOB_MAGIC);
  if (g_haveStoredTuning) {
    g_sensor = blob.s;
  }

  prefs.end();
}

// Apply loaded settings to camera hardware
static void applyCameraSettingsFromNVS() {
  loadAppSettingsFromNVS();

  // The OV3660 comes out of reset upside down with strong colours; the
  // CameraWebServer example corrects that the same way. Only do it when no
  // tuning block has been stored yet, so a user choice is never overwritten.
  if (!g_haveStoredTuning) {
    sensor_t* s0 = esp_camera_sensor_get();
    if (s0 && s0->id.PID == OV3660_PID) {
      g_sensor.vflip      = true;
      g_sensor.brightness = 1;
      g_sensor.saturation = -2;
    }
  }

  // A different camera module may have a lower limit than the stored setting.
  // Fall back to VGA and save that, so the choice stops being invalid.
  const uint8_t wantedRes = g_resolutionIndex;
  clampResolutionToSensor();
  if (wantedRes != g_resolutionIndex) {
    Serial.printf("[cap] stored resolution %s does not fit %s; using %s\n",
                  CAMERA_FRAMESIZE_LABELS[wantedRes], sensorName(),
                  CAMERA_FRAMESIZE_LABELS[g_resolutionIndex]);
    saveAppSettingsToNVS();
  }
  MOTION_THRESHOLD = CAMERA_MOTION_THRESHOLD_OPTIONS[g_motionThreshIndex];
  sensor_t* s = esp_camera_sensor_get();
  if (s) {
    setCameraMode(PIXFORMAT_JPEG, CAMERA_FRAMESIZE_OPTIONS[g_resolutionIndex],
                  CAMERA_QUALITY_OPTIONS[g_qualityIndex]);
    applySensorSettings(s);
  }
  Serial.printf("Sensor %s, resolution %s (index %u, highest allowed %u)\n",
                sensorName(), CAMERA_FRAMESIZE_LABELS[g_resolutionIndex],
                (unsigned)g_resolutionIndex, (unsigned)sensorMaxResIndex());
}

// =========================
// Still capture + settings snapshot
// =========================
// GET /capture -> one JPEG frame.
// This is the endpoint a phone app uses to save an image without an SD card:
// it returns the frame directly in the response body.
//   ?save=1 / ?save=0 overrides the stored "save snapshots to SD" preference.
static esp_err_t capture_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  bool saveToSd = g_snapshotSaveEnabled;
  char query[96] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char v[8] = {0};
    if (httpd_query_key_value(query, "save", v, sizeof(v)) == ESP_OK) {
      saveToSd = (atoi(v) != 0);
    }
  }

  if (xSemaphoreTake(g_cam_mutex, portMAX_DELAY) != pdTRUE) return ESP_FAIL;

  // A motion check may have left the sensor in grayscale. Force JPEG mode and
  // re-apply tuning before grabbing, otherwise the "still" comes back as raw
  // grayscale bytes with an image/jpeg content type.
  restoreJpegModeLocked();
  delay(30);  // let the sensor settle after the mode switch

  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    xSemaphoreGive(g_cam_mutex);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "capture failed");
    return ESP_FAIL;
  }

  // Copy out under the lock so the frame buffer can be returned immediately
  // and a concurrent stream/record cannot recycle it mid-send.
  const size_t   len    = fb->len;
  const bool     isJpeg = (fb->format == PIXFORMAT_JPEG);
  uint8_t* copy = (uint8_t*)ps_malloc(len);
  if (copy) memcpy(copy, fb->buf, len);
  esp_camera_fb_return(fb);
  xSemaphoreGive(g_cam_mutex);

  if (!copy) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    return ESP_FAIL;
  }

  if (saveToSd && g_sdAvailable && isJpeg) {
    char path[48];
    snprintf(path, sizeof(path), "/snap_%06lu.jpg", (unsigned long)g_snapshotCounter++);
    if (xSemaphoreTake(g_sd_mutex, portMAX_DELAY) == pdTRUE) {
      File f = SD.open(path, FILE_WRITE);
      if (f) {
        f.write(copy, len);
        f.close();
      }
      xSemaphoreGive(g_sd_mutex);
    }
  }

  httpd_resp_set_type(req, isJpeg ? "image/jpeg" : "application/octet-stream");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  esp_err_t res = httpd_resp_send(req, (const char*)copy, len);
  free(copy);
  return res;
}

// GET /sensor -> every current setting as JSON.
// The web UI builds its controls from this, so labels can never drift away
// from the firmware's option arrays the way the hardcoded selects did.
static esp_err_t sensor_handler(httpd_req_t *req) {
  if (nvs_check_auth(req) != ESP_OK) return ESP_FAIL;

  const SensorSettings& c = g_sensor;
  String j = "{";
  j += "\"resolutionIndex\":"   + String(g_resolutionIndex);
  j += ",\"qualityIndex\":"      + String(g_qualityIndex);
  j += ",\"motionThreshIndex\":" + String(g_motionThreshIndex);
  j += ",\"frameIntervalMs\":"   + String(g_frameIntervalMs);
  j += ",\"motionEnabled\":"     + String(g_motionEnabled ? 1 : 0);
  j += ",\"bleEnabled\":"        + String(g_bleEnabled ? 1 : 0);
  j += ",\"snapshotSave\":"      + String(g_snapshotSaveEnabled ? 1 : 0);
  j += ",\"clipSeconds\":"       + String(g_clipDurationSec);
  // Sensor facts travel with the settings so the page never offers a size the
  // fitted sensor cannot produce.
  j += ",\"sensor\":\""          + String(sensorName()) + "\"";
  j += ",\"resMax\":"            + String(sensorMaxResIndex());
  j += ",\"psram\":"             + String(g_caps.psram ? 1 : 0);
  j += ",\"sensorPid\":"         + String(g_caps.pid);
  j += ",\"resolutions\":[";
  const uint8_t resMax = sensorMaxResIndex();
  for (uint8_t i = 0; i <= resMax && i < CAMERA_RES_COUNT; i++) {
    if (i) j += ",";
    j += "\"" + String(CAMERA_FRAMESIZE_LABELS[i]) + "\"";
  }
  j += "]";
  j += ",\"brightness\":"        + String(c.brightness);
  j += ",\"contrast\":"          + String(c.contrast);
  j += ",\"saturation\":"        + String(c.saturation);
  j += ",\"sharpness\":"         + String(c.sharpness);
  j += ",\"denoise\":"           + String(c.denoise);
  j += ",\"ae_level\":"          + String(c.ae_level);
  j += ",\"special_effect\":"    + String(c.special_effect);
  j += ",\"wb_mode\":"           + String(c.wb_mode);
  j += ",\"gainceiling\":"       + String(c.gainceiling);
  j += ",\"agc_gain\":"          + String(c.agc_gain);
  j += ",\"ae_value\":"          + String(c.ae_value);
  j += ",\"awb\":"               + String(c.awb ? 1 : 0);
  j += ",\"awb_gain\":"          + String(c.awb_gain ? 1 : 0);
  j += ",\"aec\":"               + String(c.aec ? 1 : 0);
  j += ",\"aec2\":"              + String(c.aec2 ? 1 : 0);
  j += ",\"agc\":"               + String(c.agc ? 1 : 0);
  j += ",\"bpc\":"               + String(c.bpc ? 1 : 0);
  j += ",\"wpc\":"               + String(c.wpc ? 1 : 0);
  j += ",\"raw_gma\":"           + String(c.raw_gma ? 1 : 0);
  j += ",\"lenc\":"              + String(c.lenc ? 1 : 0);
  j += ",\"dcw\":"               + String(c.dcw ? 1 : 0);
  j += ",\"hmirror\":"           + String(c.hmirror ? 1 : 0);
  j += ",\"vflip\":"             + String(c.vflip ? 1 : 0);
  j += ",\"colorbar\":"          + String(c.colorbar ? 1 : 0);
  j += "}";

  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, j.c_str(), j.length());
}

// ---------------------------------------------------------------------------
// Captive-portal probes.
//
// Android, iOS, Windows and Firefox each ask one fixed URL as soon as a phone
// joins a new network. They keep the network only when the answer looks like a
// login page. A plain 404 makes Android mark the access point as "no internet"
// and go back to the home network, which is why an Android phone would not stay
// on the camera. Answering with a redirect to the camera page marks the access
// point as a captive portal instead: the phone stays joined and offers
// "Sign in to network", which opens the camera UI.
//
// These routes never need the device login. A probe cannot sign in, and a 401
// would make the phone drop the network again.
// ---------------------------------------------------------------------------
static esp_err_t captive_handler(httpd_req_t *req) {
  // Send the phone to whichever address this camera can answer on right now.
  static char target[64];
  const String host = g_apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
  snprintf(target, sizeof(target), "http://%s/", host.c_str());

  // One line per check: this is how you see that a phone actually ran its
  // internet check instead of sitting on "no internet".
  Serial.printf("[captive] %s\n", req->uri);

  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", target);
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_send(req, "Open the camera page\n", HTTPD_RESP_USE_STRLEN);
}

static void registerHandlers(httpd_handle_t server) {
  if (!server) return;

    httpd_uri_t uris[] = {
    // Pages
    { .uri="/",          .method=HTTP_GET, .handler=index_handler,     .user_ctx=NULL },
    { .uri="/live",      .method=HTTP_GET, .handler=live_handler,      .user_ctx=NULL },
    { .uri="/camera",    .method=HTTP_GET, .handler=camera_handler,    .user_ctx=NULL },
    { .uri="/tuning",    .method=HTTP_GET, .handler=tuning_handler,    .user_ctx=NULL },
    { .uri="/still",     .method=HTTP_GET, .handler=still_handler,     .user_ctx=NULL },
    { .uri="/sound",     .method=HTTP_GET, .handler=sound_handler,     .user_ctx=NULL },
    { .uri="/tools",     .method=HTTP_GET, .handler=tools_handler,     .user_ctx=NULL },
    { .uri="/hardware",  .method=HTTP_GET, .handler=hardware_handler,  .user_ctx=NULL },
    { .uri="/wifi",      .method=HTTP_GET, .handler=wifi_handler,      .user_ctx=NULL },
    { .uri="/bluetooth", .method=HTTP_GET, .handler=bluetooth_handler, .user_ctx=NULL },
    { .uri="/clips",     .method=HTTP_GET, .handler=clips_handler,     .user_ctx=NULL },
    // /setup stays as an alias of /wifi, so old links and bookmarks work.
    { .uri="/setup",     .method=HTTP_GET, .handler=setup_handler,     .user_ctx=NULL },

    // API
    { .uri="/status",    .method=HTTP_GET, .handler=status_handler,    .user_ctx=NULL },
    { .uri="/control",   .method=HTTP_GET, .handler=control_handler,   .user_ctx=NULL },
    { .uri="/stream",    .method=HTTP_GET, .handler=stream_handler,    .user_ctx=NULL },
    { .uri="/capture",   .method=HTTP_GET, .handler=capture_handler,   .user_ctx=NULL },
    { .uri="/sensor",    .method=HTTP_GET, .handler=sensor_handler,    .user_ctx=NULL },
    { .uri="/file",      .method=HTTP_GET, .handler=file_handler,      .user_ctx=NULL },
    { .uri="/download",  .method=HTTP_GET, .handler=download_handler,  .user_ctx=NULL },
    // The settings API answers both verbs; the web UI posts.
    { .uri="/settings",  .method=HTTP_GET,  .handler=settings_handler, .user_ctx=NULL },
    { .uri="/settings",  .method=HTTP_POST, .handler=settings_handler, .user_ctx=NULL },
    { .uri="/scan",      .method=HTTP_GET, .handler=scan_handler,      .user_ctx=NULL },
    { .uri="/connect",   .method=HTTP_GET, .handler=connect_handler,   .user_ctx=NULL },
    // Erases the card and makes a fresh FAT32 filesystem on it.
    { .uri="/formatcard", .method=HTTP_POST, .handler=format_card_handler, .user_ctx=NULL },
    // Deletes the stored network name and password, then restarts.
    { .uri="/forget",    .method=HTTP_GET, .handler=forget_handler,    .user_ctx=NULL },
    { .uri="/setauth",   .method=HTTP_POST, .handler=setauth_handler,  .user_ctx=NULL },
    { .uri="/setcert",   .method=HTTP_POST, .handler=setcert_handler,  .user_ctx=NULL },
    // Records the microphone and returns a WAV file in the body.
    { .uri="/audio",     .method=HTTP_GET, .handler=audio_handler,     .user_ctx=NULL },
    { .uri="/blescan",   .method=HTTP_GET, .handler=blescan_handler,   .user_ctx=NULL },
    { .uri="/hid",       .method=HTTP_POST, .handler=hid_handler,      .user_ctx=NULL },
    // Battery divider, button map and I2C bus.
    { .uri="/power",     .method=HTTP_GET,  .handler=power_handler,    .user_ctx=NULL },
    { .uri="/power",     .method=HTTP_POST, .handler=power_handler,    .user_ctx=NULL },
    { .uri="/inputs",    .method=HTTP_GET,  .handler=inputs_handler,   .user_ctx=NULL },
    { .uri="/inputmap",  .method=HTTP_POST, .handler=inputmap_handler, .user_ctx=NULL },
    { .uri="/i2c",       .method=HTTP_GET,  .handler=i2c_handler,      .user_ctx=NULL },

    // Network reachability probes. The paths are fixed by the operating
    // systems, so every one of them must answer.
    { .uri="/generate_204",           .method=HTTP_GET, .handler=captive_handler, .user_ctx=NULL },
    { .uri="/gen_204",                .method=HTTP_GET, .handler=captive_handler, .user_ctx=NULL },
    { .uri="/hotspot-detect.html",    .method=HTTP_GET, .handler=captive_handler, .user_ctx=NULL },
    { .uri="/library/test/success.html", .method=HTTP_GET, .handler=captive_handler, .user_ctx=NULL },
    { .uri="/connecttest.txt",        .method=HTTP_GET, .handler=captive_handler, .user_ctx=NULL },
    { .uri="/ncsi.txt",               .method=HTTP_GET, .handler=captive_handler, .user_ctx=NULL },
  };

  const size_t count = sizeof(uris) / sizeof(uris[0]);

  for (size_t i = 0; i < count; i++) {
    esp_err_t err = httpd_register_uri_handler(server, &uris[i]);
    if (err != ESP_OK) {
      Serial.printf("ERROR: registering %s failed (0x%x)\n", uris[i].uri, err);
    }
  }
}

static void startWebServer() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.ctrl_port = 32768;
  // HTTPD_DEFAULT_CONFIG only reserves room for 8 routes; we register far more,
  // so without this the last ones silently fail to register.
  config.max_uri_handlers = XIAOCAM_URI_COUNT + 2;

  // Each open socket costs about 4 KB of internal RAM for the server's request
  // buffer. Wi-Fi, Bluetooth and the camera leave only a few KB free on this
  // board, and the stock limit of 7 sockets is enough to run it dry, after
  // which a page request is accepted and then answered with nothing (a blank
  // white page on the phone). Four sockets serve one phone, and the oldest idle
  // socket is closed when they are all in use.
  config.max_open_sockets  = 4;
  config.lru_purge_enable  = true;
  config.backlog_conn      = 3;
  config.recv_wait_timeout = 10;
  config.send_wait_timeout = 10;

  if (httpd_start(&httpd, &config) != ESP_OK) {
    Serial.println("ERROR: httpd_start failed");
    httpd = NULL;
  } else {
    registerHandlers(httpd);
    Serial.println("Web server started on port 80");
  }

  // HTTPS (TLS) on port 443 — a separate server instance with its own handle.
  // Read server cert/key from NVS (populated once via setup page or first boot).
  // Without a certificate the TLS server cannot start at all, so do not pay for
  // the attempt: every kilobyte of internal RAM counts on this board.
  const char* nvs_cert = NULL;
  size_t nvs_cert_len = 0;
  const char* nvs_key = NULL;
  size_t nvs_key_len = 0;
  if (!loadTLSFromNVS(&nvs_cert, &nvs_cert_len, &nvs_key, &nvs_key_len)) {
    g_httpsActive = false;
    Serial.println("No TLS certificate set; HTTPS stays off (HTTP on port 80 is up)");
    return;
  }

  httpd_ssl_config_t ssl_config = HTTPD_SSL_CONFIG_DEFAULT();
  ssl_config.transport_mode = HTTPD_SSL_TRANSPORT_SECURE;
  ssl_config.port_secure = 443;
  ssl_config.httpd.max_uri_handlers = XIAOCAM_URI_COUNT + 2;
  ssl_config.httpd.ctrl_port = 32769;
  // Same memory limits as the plain server above.
  ssl_config.httpd.max_open_sockets = 4;
  ssl_config.httpd.lru_purge_enable = true;
  ssl_config.servercert = (const uint8_t*)nvs_cert;
  ssl_config.servercert_len = nvs_cert_len;
  ssl_config.prvtkey_pem = (const uint8_t*)nvs_key;
  ssl_config.prvtkey_len = nvs_key_len;
  esp_err_t ssl_err = httpd_ssl_start(&httpd_secure, &ssl_config);
  if (ssl_err == ESP_OK) {
    registerHandlers(httpd_secure);
    g_httpsActive = true;
    Serial.println("HTTPS server started on port 443");
  } else {
    httpd_secure = NULL;
    g_httpsActive = false;
    Serial.printf("HTTPS start failed: 0x%x\n", ssl_err);
  }
}

// =========================
// Camera init
// =========================
static bool initCamera() {
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;

  config.pin_d0       = Y2_GPIO_NUM;
  config.pin_d1       = Y3_GPIO_NUM;
  config.pin_d2       = Y4_GPIO_NUM;
  config.pin_d3       = Y5_GPIO_NUM;
  config.pin_d4       = Y6_GPIO_NUM;
  config.pin_d5       = Y7_GPIO_NUM;
  config.pin_d6       = Y8_GPIO_NUM;
  config.pin_d7       = Y9_GPIO_NUM;

  config.pin_xclk     = XCLK_GPIO_NUM;
  config.pin_pclk     = PCLK_GPIO_NUM;
  config.pin_vsync    = VSYNC_GPIO_NUM;
  config.pin_href     = HREF_GPIO_NUM;

  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;

  config.pin_pwdn     = PWDN_GPIO_NUM;
  config.pin_reset    = RESET_GPIO_NUM;

  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;

  config.frame_size   = CAMERA_FRAMESIZE;
  config.jpeg_quality = CAMERA_JPEG_QUALITY;
  config.fb_count     = CAMERA_FB_COUNT;
  config.fb_location  = CAMERA_FB_IN_PSRAM;
  config.grab_mode    = CAMERA_GRAB_LATEST;

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("ERROR: esp_camera_init failed: 0x%x\n", err);
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Name service for the access point (port 53, UDP)
//
// The access point hands its own address to the phone as the DNS server, but
// nothing was listening on port 53, so every name lookup failed. A phone that
// checks a name before it decides whether the network has internet
// (captive.apple.com, connectivitycheck.gstatic.com) never reached the
// captive-portal routes below, so no "Sign in to network" window appeared.
//
// This answers every A query with the camera's own address. Those name checks
// then become ordinary requests to 192.168.4.1, and the captive routes answer
// them with a redirect to the camera page, which is what makes the phone show
// the window. Nothing is forwarded: this is a closed device meant for setup.
// ---------------------------------------------------------------------------
static bool g_dnsStarted = false;

// Room for the largest plain DNS message over UDP. Static, so it does not come
// out of a task stack.
static uint8_t g_dnsIn[512];

// Answers one query. This runs in the network stack's own thread, so it needs
// no task and no stack of its own: a separate task cost 3 KB of RAM and left the
// board too short of memory to let a phone join the access point.
static void dnsAnswer(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
  if (!p || p->tot_len < 12) return;                 // shorter than a DNS header
  if ((WiFi.getMode() & WIFI_MODE_AP) == 0) return;  // no access point, no own address

  const u16_t n = pbuf_copy_partial(p, g_dnsIn, sizeof(g_dnsIn), 0);

  // Walk the question name to its zero byte. A query never uses compression.
  size_t qEnd = 12;
  while (qEnd < n && g_dnsIn[qEnd] != 0) {
    if ((g_dnsIn[qEnd] & 0xC0) != 0) return;         // compressed query: drop it
    qEnd += (size_t)g_dnsIn[qEnd] + 1;
  }
  if (qEnd + 5 > n) return;                          // bad name or cut off

  const uint16_t qtype  = (uint16_t)((g_dnsIn[qEnd + 1] << 8) | g_dnsIn[qEnd + 2]);
  const uint16_t qclass = (uint16_t)((g_dnsIn[qEnd + 3] << 8) | g_dnsIn[qEnd + 4]);
  const size_t questionEnd = qEnd + 5;               // zero byte, type and class

  const bool withAnswer = (qtype == 1 && qclass == 1);   // A record, IN class
  const size_t len = questionEnd + (withAnswer ? 16 : 0);

  struct pbuf *q = pbuf_alloc(PBUF_TRANSPORT, len, PBUF_RAM);
  if (!q) {
    Serial.println("[dns] no buffer for the reply");
    return;
  }
  uint8_t *o = (uint8_t *)q->payload;

  // Header and question, then the flags and counts that make this a reply.
  memcpy(o, g_dnsIn, questionEnd);
  o[2] = (uint8_t)(0x84 | (g_dnsIn[2] & 0x01));   // response, authoritative, keep RD
  o[3] = 0x00;                                    // no truncation, rcode 0
  o[6] = 0; o[7] = withAnswer ? 1 : 0;            // one answer, or none
  o[8] = 0; o[9] = 0;                             // no authority records
  o[10] = 0; o[11] = 0;                           // no additional records

  if (withAnswer) {
    // Name points back at the question (0xC00C), type A, class IN, 60 s TTL,
    // four bytes of address.
    static const uint8_t answer[] = {
      0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x04
    };
    memcpy(o + questionEnd, answer, sizeof(answer));
    const IPAddress ap = WiFi.softAPIP();
    for (int i = 0; i < 4; i++) o[questionEnd + sizeof(answer) + i] = ap[i];
  }
  // An empty answer is correct for AAAA and every other type: the phone then
  // falls back to the A query instead of waiting for a timeout.

  const err_t sent = udp_sendto(pcb, q, addr, port);
  if (sent != ERR_OK) Serial.printf("[dns] reply failed: %d\n", (int)sent);
  pbuf_free(q);
}

// Entry point from the network stack.
static void dnsRecv(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                    const ip_addr_t *addr, u16_t port) {
  (void)arg;
  if (!p) return;

  // One line for the first query only: it says the service is reachable without
  // filling the log with a line per lookup.
  static bool reportedFirst = false;
  if (!reportedFirst) {
    reportedFirst = true;
    Serial.printf("[dns] first query from %s\n", ipaddr_ntoa(addr));
  }

  dnsAnswer(pcb, p, addr, port);
  pbuf_free(p);
}

// Start the name service once, after the access point is up.
//
// The calls below run from the setup task, not from the network stack's own
// thread, so they must hold LOCK_TCPIP_CORE(). Without it lwIP stops on
// "assert failed: udp_new (Required to lock TCPIP core functionality!)" and the
// board reboots for ever. The receive callback runs inside that thread already
// and must not take the lock again.
static void startDnsResponder() {
  if (g_dnsStarted) return;

  struct udp_pcb *pcb = NULL;
  err_t bindResult = ERR_MEM;

  LOCK_TCPIP_CORE();
  pcb = udp_new();
  if (pcb) {
    udp_recv(pcb, dnsRecv, NULL);
    bindResult = udp_bind(pcb, IP_ADDR_ANY, 53);
    if (bindResult != ERR_OK) {
      udp_remove(pcb);
      pcb = NULL;
    }
  }
  UNLOCK_TCPIP_CORE();

  if (!pcb) {
    Serial.println(bindResult == ERR_MEM
                   ? "[dns] no memory for the name service; the portal needs the IP address"
                   : "[dns] port 53 is busy; the portal needs the IP address");
    return;
  }

  g_dnsStarted = true;
  Serial.println("[dns] answering every name lookup with 192.168.4.1");
}

// =========================
// Arduino setup/loop
// =========================
static void startSetupAP();
static void printAccessInfo();
static void staConnectTask(void* arg);

void setup() {
  Serial.begin(115200);
  delay(250);

  // Let the Wi-Fi/PHY driver explain itself on the serial console.
  esp_log_level_set("*", ESP_LOG_WARN);
  esp_log_level_set("wifi", ESP_LOG_VERBOSE);
  esp_log_level_set("phy", ESP_LOG_VERBOSE);
  esp_log_level_set("esp_phy", ESP_LOG_VERBOSE);

  Serial.println();
  Serial.println("XIAO ESP32-S3 Sense Security Cam Starting...");

  // Log WiFi disconnection reasons so auth failures are visible.
  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
      Serial.printf("[WiFi] Disconnected, reason=%d\n", info.wifi_sta_disconnected.reason);
    }
  });

  // SD init (SPI) — failure is non-fatal; camera + web UI still work.
  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS)) {
    // Say more than "failed". A card that is in the slot but formatted exFAT or
    // NTFS fails here too, and that looks the same as no card at all.
    const uint8_t cardType = (uint8_t)SD.cardType();
    unsigned long long cardMb = SD.cardSize() / (1024ULL * 1024ULL);
    Serial.printf("SD init failed (card type %u, %llu MB). Recording/clip browser disabled; streaming and controls still work.\n",
                  (unsigned)cardType, cardMb);
    // The type reads 0 after a failed mount even when a card answered, so both
    // cases have to be named. The mount error above says which one it was:
    // "no valid FAT volume" means the card is there but exFAT, NTFS or blank.
    if (cardType == CARD_NONE) {
      Serial.println("Either no card is in the slot, or the card has no FAT32 filesystem (exFAT, NTFS or blank).");
      Serial.println("Use a card formatted as FAT32, then reboot.");
    } else {
      Serial.printf("Card type %u without a FAT32 filesystem. Format it as FAT32 and reboot.\n",
                    (unsigned)cardType);
    }
    g_sdAvailable = false;
  } else {
    Serial.printf("SD card mounted: %llu MB total, %llu MB free.\n",
                  SD.totalBytes() / (1024ULL * 1024ULL),
                  (SD.totalBytes() - SD.usedBytes()) / (1024ULL * 1024ULL));
    g_sdAvailable = true;
  }

  // Camera init
  if (!initCamera()) {
    Serial.println("ERROR: Camera init failed.");
    while (true) delay(1000);
  }
  Serial.println("Camera initialized.");

  // Ask the fitted camera what it can do before any setting is applied.
  detectCameraCapabilities();

  // Free internal RAM is the scarce resource on this board: Wi-Fi, Bluetooth,
  // the camera and the web server all take from the same pool, and a few KB
  // left over shows up as pages that never arrive. The 10 s heartbeat in
  // loop() prints the free heap, which is enough to follow it.

  // ---- Credentials ----
  Preferences prefs;
  String savedSsid, savedPass;
  if (prefs.begin("wificfg", true)) {
    savedSsid = prefs.getString("ssid", "");
    savedPass = prefs.getString("pass", "");
    prefs.end();
  }
  // Every station disconnect goes through here, so the join code can print the
  // driver's reason (wrong password, no access point, protected-frame mismatch).
  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
      g_lastDiscReason = info.wifi_sta_disconnected.reason;
    }
  });

  const bool haveCreds = savedSsid.length() > 0;
  if (haveCreds) {
    g_ssid = savedSsid;
    g_pass = savedPass;
    Serial.printf("Saved Wi-Fi credentials for '%s'.\n", g_ssid.c_str());
  } else {
    Serial.println("No saved credentials — starting setup AP.");
  }
  Serial.println();

  // ---- Bring up our own AP FIRST so the device is always reachable ----
  // (Previously this happened only after two 12s join attempts, so the AP
  // did not exist for the first ~26 seconds after power-on.)
  startSetupAP();

  // Keep the radio in the state that joins reliably:
  // 1) No modem sleep. The Arduino core's station-start event handler sets
  //    esp_wifi_set_ps(WiFi.getSleep()) when STA comes up (in AP+STA mode),
  //    and the core default is WIFI_PS_MIN_MODEM. That runs during the join
  //    and let auth replies time out. setSleep(false) makes the core's own
  //    handler keep WIFI_PS_NONE.
  // 2) 8.5 dBm transmit power (WIFI_POWER_8_5dBm). Many ESP32-S3 and XIAO
  //    ESP32-S3 reports show AUTH_EXPIRE (reason 2) and ASSOC_EXPIRE
  //    (reason 4) at the default 19.5 dBm near a router, fixed by lowering
  //    the power (arduino-esp32 issue #6767, XIAO ESP32-S3 issue #8770).
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);

  // Load BLE enabled setting from NVS early so it controls whether BLE starts
  {
    Preferences prefs;
    if (prefs.begin("xicamcfg", true)) {
      g_bleEnabled = prefs.getBool("bleEnabled", true);
      prefs.end();
    }
  }

  if (g_bleEnabled) {
    BLEDevice::init("XiaoCam");
    // Ask for a large MTU so the app can write a full 63-character Wi-Fi
    // password in one go; the phone still decides the final value.
    BLEDevice::setMTU(185);
    BLEDevice::setPowerLevel(ESP_PWR_LVL_P9);

    // createServer() must be called explicitly. On the real board getServer()
    // returned null right after init(), which silently disabled BLE: the log
    // said "BLE server unavailable" and no phone could find the camera.
    BLEServer* pServer = BLEDevice::createServer();
    if (!pServer) {
      Serial.println("ERROR: BLE server unavailable; continuing without BLE");
      g_bleEnabled = false;
    } else {
    static const uint16_t XIAO_SERVICE_UUID = 0xA0A0;
    BLEService* pService = pServer->createService(BLEUUID(XIAO_SERVICE_UUID));

  // Motion Status Characteristic (notify)
  static const uint16_t MOTION_CHAR_UUID = 0xA0A1;
  pMotionChar = pService->createCharacteristic(
      BLEUUID(MOTION_CHAR_UUID),
      NIMBLE_PROPERTY::NOTIFY
  );
  pMotionChar->setValue("0");

  // Clip Status Characteristic (notify)
  static const uint16_t CLIP_CHAR_UUID = 0xA0A2;
  pClipChar = pService->createCharacteristic(
      BLEUUID(CLIP_CHAR_UUID),
      NIMBLE_PROPERTY::NOTIFY
  );
  pClipChar->setValue("idle");

  // Capture Trigger Characteristic (write from phone)
  static const uint16_t TRIGGER_CHAR_UUID = 0xA0A3;
  pTriggerChar = pService->createCharacteristic(
      BLEUUID(TRIGGER_CHAR_UUID),
      NIMBLE_PROPERTY::WRITE
  );
  pTriggerChar->setValue("0");
  pTriggerChar->setCallbacks(new TriggerWriteCallbacks());

  // Device Info Characteristic (read)
  static const uint16_t INFO_CHAR_UUID = 0xA0A4;
  pInfoChar = pService->createCharacteristic(
      BLEUUID(INFO_CHAR_UUID),
      NIMBLE_PROPERTY::READ
  );
  pInfoChar->setValue("XiaoCam ESP32-S3");

  // Wi-Fi handover (app sets up the camera without the web page).
  static const uint16_t WIFI_SSID_CHAR_UUID = 0xA0A5;
  BLECharacteristic* pSsidChar = pService->createCharacteristic(
      BLEUUID(WIFI_SSID_CHAR_UUID),
      NIMBLE_PROPERTY::WRITE
  );
  pSsidChar->setValue("");
  pSsidChar->setCallbacks(new WifiSsidCallbacks());

  static const uint16_t WIFI_PASS_CHAR_UUID = 0xA0A7;
  BLECharacteristic* pPassChar = pService->createCharacteristic(
      BLEUUID(WIFI_PASS_CHAR_UUID),
      NIMBLE_PROPERTY::WRITE
  );
  pPassChar->setValue("");
  pPassChar->setCallbacks(new WifiPassCallbacks());

  static const uint16_t NET_CHAR_UUID = 0xA0A6;
  pNetChar = pService->createCharacteristic(
      BLEUUID(NET_CHAR_UUID),
      NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY
  );
  pNetChar->setValue("{\"mode\":\"ap\",\"ip\":\"192.168.4.1\",\"connected\":false}");

  // No pService->start() here: NimBLE starts its services when the server
  // starts, and calling start() only raised a deprecation warning.
    BLEAdvertising* adv = BLEDevice::getAdvertising();
    adv->enableScanResponse(true);
    // The service UUID must be in the advertising packet. Without it a phone
    // that filters its scan on the XiaoCam service finds nothing at all, which
    // is exactly what happened before: the camera advertised, the app saw no
    // device. The name goes in too, so the scan list is readable.
    adv->addServiceUUID(BLEUUID(XIAO_SERVICE_UUID));
    adv->setName(AP_SSID);
    BLEDevice::startAdvertising();
    Serial.printf("BLE advertising as 'XiaoCam' (%s)\n",
                  BLEDevice::getAddress().toString().c_str());

    // Seven: motion, clip, trigger, info, SSID, password and network state.
    Serial.println("BLE service ready with 7 characteristics");
    }  // pServer valid
  }
  else {
    Serial.println("BLE disabled per settings");
  }

  startWebServer();

  // mDNS: the camera answers at http://xiaocam.local, so a computer or a
  // phone on the same network does not need to know the IP address.
  // mDNS costs about 6 KB of internal RAM and is only useful when the camera is
  // a client on a home network; on its own access point the name adds nothing
  // and the memory is needed to serve pages.
  startMdns();

  // Load camera settings from NVS (applied to hardware on boot)
  applyCameraSettingsFromNVS();

  // Hardware extras: battery divider pin, button map and I2C pins.
  loadHardwareConfig();
  analogReadResolution(12);
  // The attenuation is set on the first battery read instead: configuring it
  // here, before the pin is an analog input, logs "Pin is not configured as
  // analog channel" on the real board.

  // ---- Then try to join the saved network, without blocking the AP/UI ----
  if (haveCreds) {
    xTaskCreate(staConnectTask, "sta_join", 4096, NULL, 1, NULL);
  }

  // Start recording first clip
  g_clipStartMs = millis();
  g_lastFrameMs = millis();
  startNewClip(0);

  printAccessInfo();
}

// Channel a nearby scanner reliably reports (the Mac sweep shows ch6), so our
// own beacon can be identified in an external scan.
static const int AP_CHANNEL = 6;

static void startSetupAP() {
  g_apMode = true;

  // Deliberately vanilla: pure AP mode, default TX power, default max clients.
  // Anything unusual here is one more variable between "driver says OK" and
  // "a phone can actually see the beacon".
  WiFi.persistent(false);
  WiFi.mode(WIFI_AP);
  delay(100);

  const bool apOk = WiFi.softAP(AP_SSID, loadOrCreateApPassword(), AP_CHANNEL);
  delay(200);

  // Force plain 20 MHz and no power save: HT40 in a crowded 2.4 GHz band and
  // modem sleep are both known sources of "AP exists but clients can't see or
  // join it" behaviour.
  esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
  esp_wifi_set_ps(WIFI_PS_NONE);

  if (!apOk) {
    Serial.println("ERROR: softAP start failed.");
    return;
  }

  // Without this the phone cannot look up a name, so its internet check never
  // reaches the captive-portal routes.
  startDnsResponder();

  wifi_mode_t m = WIFI_MODE_NULL;
  esp_wifi_get_mode(&m);
  uint8_t ch = 0;
  wifi_second_chan_t sc = WIFI_SECOND_CHAN_NONE;
  esp_wifi_get_channel(&ch, &sc);
  int8_t txp = 0;
  esp_wifi_get_max_tx_power(&txp);
  uint8_t apMac[6] = {0}, staMac[6] = {0};
  esp_wifi_get_mac(WIFI_IF_AP, apMac);
  esp_wifi_get_mac(WIFI_IF_STA, staMac);

  Serial.printf("AP up: SSID '%s'  password '%s'\n", AP_SSID, loadOrCreateApPassword());
  Serial.printf("  IP %s\n", WiFi.softAPIP().toString().c_str());
  Serial.printf("  mode=%d channel=%d (req %d) txpower=%.1f dBm clients=%d\n",
                (int)m, (int)ch, AP_CHANNEL, txp / 4.0f,
                WiFi.softAPgetStationNum());
  Serial.printf("  AP MAC %02X:%02X:%02X:%02X:%02X:%02X  STA MAC %02X:%02X:%02X:%02X:%02X:%02X\n",
                apMac[0], apMac[1], apMac[2], apMac[3], apMac[4], apMac[5],
                staMac[0], staMac[1], staMac[2], staMac[3], staMac[4], staMac[5]);

  wifi_country_t country;
  if (esp_wifi_get_country(&country) == ESP_OK) {
    Serial.printf("  country=%c%c start_ch=%d nchan=%d policy=%d\n",
                  country.cc[0], country.cc[1], country.schan, country.nchan,
                  (int)country.policy);
  }
  wifi_bandwidth_t bw = WIFI_BW_HT20;
  esp_wifi_get_bandwidth(WIFI_IF_AP, &bw);
  wifi_ps_type_t ps = WIFI_PS_NONE;
  esp_wifi_get_ps(&ps);
  Serial.printf("  bandwidth=%d  ps=%d\n", (int)bw, (int)ps);
}

static void printAccessInfo() {
  const bool sta = (WiFi.status() == WL_CONNECTED);
  const String host = sta ? WiFi.localIP().toString() : WiFi.softAPIP().toString();

  Serial.println("Open:");
  Serial.printf("  UI:     http://%s/\n", host.c_str());
  Serial.printf("  Setup:  http://%s/setup\n", host.c_str());
  Serial.printf("  Stream: http://%s/stream\n", host.c_str());
  Serial.printf("  Clips:  http://%s/clips\n", host.c_str());
  if (!sta) {
    Serial.printf("Join the '%s' AP (password '%s') to configure Wi-Fi.\n", AP_SSID, loadOrCreateApPassword());
  }
}

// Start mDNS once. Safe to call from the boot path and from a join task.
static void startMdns() {
  if (g_mdnsStarted) return;
  if (!MDNS.begin("xiaocam")) {
    Serial.println("WARNING: mDNS did not start; use the IP address");
    return;
  }
  MDNS.addService("http", "tcp", 80);
  g_mdnsStarted = true;
  Serial.println("mDNS ready: http://xiaocam.local");
}

// Join the stored network in the background so the setup AP keeps serving.
static void staConnectTask(void* arg) {
  (void)arg;

  // The STA interface must be enabled to join, so go AP+STA for the attempt.
  WiFi.mode(WIFI_AP_STA);
  vTaskDelay(pdMS_TO_TICKS(100));
  WiFi.setAutoReconnect(false);
  WiFi.setSleep(false);
  Serial.printf("[wifi] join radio: sleep=%d, max tx power %.1f dBm\n",
                (int)WiFi.getSleep(), (int)WiFi.getTxPower() / 4.0f);

  // One sweep at boot, then stop and stay reachable on the setup AP. A second
  // sweep after 5 s was tried and removed: in repeated cold boots it did not
  // join either, and it made a failed boot wait 45 s longer for the answer.
  if (joinNetwork(g_ssid, g_pass, "boot")) {
    g_apMode = false;   // station is now the primary link (AP stays up for setup)
  } else if (g_joinInProgress) {
    // The phone or the web page sent new details while this sweep was running.
    // Clearing the station config here would cancel the newer attempt.
    Serial.println("Boot join replaced by a newer request.");
  } else {
    Serial.println("Join failed - staying in setup AP mode.");
    esp_wifi_disconnect();
    wifi_config_t blank;
    memset(&blank, 0, sizeof(blank));
    esp_wifi_set_config(WIFI_IF_STA, &blank);
  }

  vTaskDelete(NULL);
}

void loop() {
  const uint32_t now = millis();

  // Liveness heartbeat every 10s — makes "is the board actually running?"
  // answerable from the serial log alone.
  static uint32_t lastHeartbeat = 0;
  if ((uint32_t)(now - lastHeartbeat) >= 10000) {
    lastHeartbeat = now;
    Serial.printf("[hb] %lus up=%lus mode=%s ip=%s clients=%d heap=%u frames=%lu\n",
                  (unsigned long)(now / 1000),
                  (unsigned long)(now / 1000),
                  g_apMode ? "AP" : "STA",
                  (g_apMode ? WiFi.softAPIP() : WiFi.localIP()).toString().c_str(),
                  g_apMode ? WiFi.softAPgetStationNum() : (WiFi.status() == WL_CONNECTED ? 1 : 0),
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned long)g_frameCounter);
  }

  // Buttons and touch pads: poll often enough to feel instant, and run any
  // action that was queued. Both calls are cheap when nothing is mapped.
  pollHardwareButtons();
  serviceHardwareRequests();

  // Motion check — only relevant when recording to SD; without an SD card,
  // skip sensor reconfiguration so the live stream remains stable.
  if (g_sdAvailable && g_motionEnabled && (uint32_t)(now - g_lastMotionCheckMs) >= MOTION_CHECK_MS) {
    motionCheckAndUpdate(now);
    g_lastMotionCheckMs = now;
  }

  // Simple color-based object detection enhancement
  // The firmware streams JPEG frames; object detection is performed on the phone
  // but we mark motion activity that the app can use for notifications
  // Large motion areas trigger the recording state more aggressively
  static uint32_t lastMotionMarkMs = 0;
  if (g_motionActiveUntil > now && (uint32_t)(now - lastMotionMarkMs) >= 5000) {
    lastMotionMarkMs = now;
    // Keep motion active for 5s intervals if detected
  }

  // Update BLE characteristics for phone app
  static uint32_t lastBleUpdate = 0;
  if ((uint32_t)(now - lastBleUpdate) >= 500) {
    lastBleUpdate = now;

    // These stay null when BLE is disabled or failed to initialise.
    if (pMotionChar && pClipChar) {
      pMotionChar->setValue(g_motionEnabled ? "1" : "0");
      pMotionChar->notify();

      pClipChar->setValue(g_recordingEnabled ? "recording" : "idle");
      pClipChar->notify();
    }

    // Network state for the app: it polls this until it sees an address, then
    // switches from Bluetooth to HTTP.
    if (pNetChar) {
      // The app parses exactly these four fields (see NetState in
      // app/lib/ble.dart), so keep the names and the string "true" in step.
      //   connected  the camera is on a network and "ip" can be used
      //   ip         its address, empty while it has none
      //   joining    an attempt is running; the app should wait
      //   error      why the last attempt failed, empty when none did
      char net[224];
      const bool sta = (WiFi.status() == WL_CONNECTED) && !g_apMode;
      snprintf(net, sizeof(net),
               "{\"connected\":%s,\"ip\":\"%s\",\"joining\":%s,\"error\":\"%s\"}",
               sta ? "true" : "false",
               sta ? WiFi.localIP().toString().c_str() : "",
               g_joinInProgress ? "true" : "false",
               sta ? "" : g_joinError.c_str());
      pNetChar->setValue(net);
      pNetChar->notify();
    }
  }

  // Determine whether we should write frames
  bool shouldWriteFrames = g_sdAvailable && g_recordingEnabled;
  if (g_motionEnabled) {
    // record only when motion is active (or in hold window)
    shouldWriteFrames = shouldWriteFrames && ((int32_t)(g_motionActiveUntil - now) > 0);
  }

  // Restart clip timing when recording resumes, otherwise a long idle period
  // makes the very next frame rotate the clip immediately (deleting an old one).
  static bool s_wasWriting = false;
  if (shouldWriteFrames && !s_wasWriting) {
    g_clipStartMs = now;
    g_lastFrameMs = now;
  }
  s_wasWriting = shouldWriteFrames;

  // Rotate clips by time only while actively writing frames (prevents empty clip spam)
  if (shouldWriteFrames && (uint32_t)(now - g_clipStartMs) >= (uint32_t)g_clipDurationSec * 1000UL) {
    uint8_t next = (uint8_t)((g_currentClipIndex + 1) % MAX_CLIPS);
    if (!startNewClip(next)) {
      g_clipStartMs = now; // prevent rapid retry
    }
  }

  // Write a frame periodically only if we should
  if (shouldWriteFrames && (uint32_t)(now - g_lastFrameMs) >= g_frameIntervalMs) {
    if (xSemaphoreTake(g_cam_mutex, portMAX_DELAY) == pdTRUE) {
      camera_fb_t* fb = esp_camera_fb_get();
      if (fb) {
        if (!saveCurrentFrameAsJpg(fb)) {
          Serial.println("WARN: Failed to save frame to SD.");
        }
        esp_camera_fb_return(fb);
      } else {
        Serial.println("WARN: Camera frame capture failed.");
      }
      xSemaphoreGive(g_cam_mutex);
      g_lastFrameMs = now;
    }
    // If we couldn't take the camera mutex (motion detection is active),
    // just skip this frame; next loop() iteration will retry.
  }

  delay(1);
}
