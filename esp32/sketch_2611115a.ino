#include <Arduino.h>
#include "esp_camera.h"
#include "esp_http_server.h"
#include "img_converters.h"
#include "esp_heap_caps.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <ESP32Servo.h>
#include <quirc.h>
#include "esp_arduino_version.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Camera pins for the Freenove ESP32-S3 WROOM CAM.
static const int PWDN_GPIO_NUM = -1;
static const int RESET_GPIO_NUM = -1;
static const int XCLK_GPIO_NUM = 15;
static const int SIOD_GPIO_NUM = 4;
static const int SIOC_GPIO_NUM = 5;
static const int Y2_GPIO_NUM = 11;
static const int Y3_GPIO_NUM = 9;
static const int Y4_GPIO_NUM = 8;
static const int Y5_GPIO_NUM = 10;
static const int Y6_GPIO_NUM = 12;
static const int Y7_GPIO_NUM = 18;
static const int Y8_GPIO_NUM = 17;
static const int Y9_GPIO_NUM = 16;
static const int VSYNC_GPIO_NUM = 6;
static const int HREF_GPIO_NUM = 7;
static const int PCLK_GPIO_NUM = 13;

// ==================== KONFIGURASI ====================
const char* WIFI_SSID = "YOUR_WIFI";
const char* WIFI_PASS = "YOUR_PASS";
const char* API_URL = "https://<project-ref>.supabase.co/functions/v1/gate-scan";
const char* GATE_KEY = "PASTE-YOUR-RAW-KEY-HERE";
const char* MDNS_HOST = "gate-cam";  // Akses via http://gate-cam.local/

const int BUZZER_PIN = 3;
const int SERVO_PIN = 14;
const int GATE_CLOSED_ANGLE = 0;
const int GATE_OPEN_ANGLE = 90;
const int BUZZER_ON = LOW;
const int BUZZER_OFF = HIGH;

const int AUX_PASS_EVERY = 3;  // heavy long-range pass on 1 of N empty frames (1 = every frame)
const unsigned long QR_REARM_TIMEOUT_MS = 2000;
const unsigned long GATE_OPEN_DURATION_MS = 3000;
const unsigned long TRACKER_HOLD_MS = 700;
const unsigned long AE_CYCLE_INTERVAL_MS = 1200;

const framesize_t QR_FRAME_SIZE_PSRAM = FRAMESIZE_SVGA;    // 800x600 (use FRAMESIZE_XGA for longer QR range, lower FPS)
const framesize_t QR_FRAME_SIZE_NO_PSRAM = FRAMESIZE_VGA;  // 640x480 native capture

const uint16_t WEB_PORT = 80;
const uint16_t STREAM_PORT = 81;

// Exposure cycle covers bright phone screens (-2, -1) and dim printed paper (0, +1).
static const int AE_LEVELS[] = {-1, 0, -2, 1};
static const int AE_LEVEL_COUNT = sizeof(AE_LEVELS) / sizeof(AE_LEVELS[0]);

// MJPEG multipart markers
static const char* STREAM_CONTENT_TYPE =
    "multipart/x-mixed-replace;boundary=123456789000000000000987654321";
static const char* STREAM_BOUNDARY =
    "\r\n--123456789000000000000987654321\r\n";
static const char* STREAM_PART =
    "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

struct FrameRoi {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

struct RoiTransform {
  int dstOffX = 0;
  int dstOffY = 0;
  int dstActW = 0;
  int dstActH = 0;
  FrameRoi srcRoi;
};

struct NativeBox {
  bool valid = false;
  int minX = 0;
  int minY = 0;
  int maxX = 0;
  int maxY = 0;
};

struct TrackedTarget {
  bool active = false;
  float cx = 0.0f;
  float cy = 0.0f;
  float span = 0.0f;
  unsigned long lastSeenAt = 0;
};

struct DecodePassResult {
  bool decoded = false;
  bool candidateFound = false;
  bool mirrored = false;
  quirc_decode_error_t lastError = QUIRC_SUCCESS;
  int gridModules = 0;
  NativeBox nativeBox;
};

struct MonitorStats {
  float fps = 0.0f;
  int frameW = 0;
  int frameH = 0;
  int previewW = 0;
  int previewH = 0;
  int aeLevel = -1;
  bool aeAuto = true;
  int vflip = 1;
  int hmirror = 0;
  bool trackActive = false;
  int trackSpan = 0;
  float focusScore = 0.0f;
  float pxPerModule = 0.0f;
  bool gateOpen = false;
  uint32_t totalScans = 0;
  uint32_t totalAccepted = 0;
  uint32_t totalDenied = 0;
  int lastHttpStatus = 0;
  bool hasLastQr = false;
  unsigned long lastQrAtMs = 0;
  char lastQrText[128] = "";
  char lastDecision[24] = "MENUNGGU";
  char lastErrorText[96] = "-";
};

// ==================== GLOBAL OBJECTS ====================
Servo gateServo;
WiFiClientSecure apiClient;
HTTPClient apiHttp;
httpd_handle_t webServer = nullptr;
httpd_handle_t streamServer = nullptr;

struct quirc* qrDecoder = nullptr;
struct quirc_code qrCodeBuffer;
struct quirc_data qrDataBuffer;
struct quirc_code qrMirroredBuffer;

TrackedTarget tracker;
String lastSubmittedCode;
unsigned long lastQrDetectedAt = 0;
unsigned long lastDecodeErrorLogAt = 0;
unsigned long lastCandidateSeenAt = 0;
unsigned long lastAeStepAt = 0;
unsigned long gateCloseAt = 0;
bool gateIsOpen = false;

int aeLevelIndex = 0;
int currentAeLevel = -1;
volatile bool aeAutoMode = true;
int currentVflip = 1;
int currentHmirror = 0;
int auxPassCycle = 0;

int qrWorkWidth = 0;
int qrWorkHeight = 0;

// Shared preview buffer (Core 1 produces, Core 0 JPEG-encodes & streams)
SemaphoreHandle_t previewMutex = nullptr;
SemaphoreHandle_t statsMutex = nullptr;
portMUX_TYPE gateMux = portMUX_INITIALIZER_UNLOCKED;

uint8_t* previewGray = nullptr;
uint8_t* streamGray = nullptr;           // private copy for JPEG encoding
QueueHandle_t decodeQueue = nullptr;     // holds the newest frame for the QR decoder
volatile float streamFps = 0.0f;
int previewCapW = 0;
int previewCapH = 0;
volatile int previewWidth = 0;
volatile int previewHeight = 0;
volatile bool previewReady = false;
volatile bool previewEverWritten = false;
volatile int activeStreamClients = 0;
volatile unsigned long lastCaptureReqAt = 0;

volatile bool showOverlay = true;
volatile uint8_t streamJpegQuality = 60;

// Command queue from Web UI (Core 0) -> Camera/Gate task (Core 1)
volatile bool pendingManualOpen = false;
volatile bool pendingBeep = false;
volatile bool pendingResetTracker = false;
volatile bool pendingApplyAe = false;
volatile bool pendingAeAutoVal = true;
volatile int pendingAeLevelVal = -1;
volatile bool pendingApplyVflip = false;
volatile int pendingVflipVal = 1;
volatile bool pendingApplyHmirror = false;
volatile int pendingHmirrorVal = 0;

// Visual overlay hold
NativeBox lastOverlayBox;
FrameRoi lastOverlayRoi;
bool lastOverlayRoiValid = false;
unsigned long lastOverlayAt = 0;

MonitorStats gStats;

// ==================== DASHBOARD HTML ====================
static const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!doctype html>
<html lang="id">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Gate QR Camera Monitor</title>
<style>
  :root{--bg:#0f172a;--card:#1e293b;--line:#334155;--text:#e2e8f0;--muted:#94a3b8;--ok:#22c55e;--warn:#f59e0b;--err:#ef4444;--accent:#38bdf8}
  *{box-sizing:border-box}
  body{margin:0;background:var(--bg);color:var(--text);font:14px/1.45 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}
  .wrap{max-width:1080px;margin:0 auto;padding:14px}
  header{display:flex;flex-wrap:wrap;gap:8px;align-items:center;justify-content:space-between;margin-bottom:12px}
  h1{margin:0;font-size:18px}
  .badges{display:flex;flex-wrap:wrap;gap:6px}
  .badge{padding:4px 10px;border-radius:999px;font-size:12px;font-weight:600;background:var(--card);border:1px solid var(--line)}
  .badge.ok{color:#86efac;border-color:#166534;background:#052e16}
  .badge.warn{color:#fde68a;border-color:#92400e;background:#451a03}
  .badge.err{color:#fca5a5;border-color:#991b1b;background:#450a0a}
  .grid{display:grid;grid-template-columns:1.45fr 1fr;gap:12px}
  @media(max-width:860px){.grid{grid-template-columns:1fr}}
  .card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:12px}
  .video-box{position:relative;background:#020617;border-radius:8px;overflow:hidden;border:1px solid var(--line);min-height:240px;display:flex;align-items:center;justify-content:center}
  .video-box img{width:100%;height:auto;display:block}
  .video-off{color:var(--muted);padding:40px 12px;text-align:center}
  .toolbar{display:flex;flex-wrap:wrap;gap:8px;margin-top:10px}
  button,select{background:#0f172a;color:var(--text);border:1px solid var(--line);border-radius:8px;padding:8px 12px;font:inherit;cursor:pointer}
  button:hover,select:hover{border-color:var(--accent)}
  button.primary{background:#0284c7;border-color:#0284c7;color:#fff;font-weight:600}
  button.ok{background:#15803d;border-color:#16a34a;color:#fff;font-weight:600}
  button.active{background:#0369a1;border-color:var(--accent);color:#fff}
  .kpis{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-bottom:10px}
  @media(max-width:480px){.kpis{grid-template-columns:repeat(2,1fr)}}
  .kpi{background:#0f172a;border:1px solid var(--line);border-radius:8px;padding:8px 10px}
  .kpi .lbl{font-size:11px;color:var(--muted);text-transform:uppercase;letter-spacing:.03em}
  .kpi .val{font-size:16px;font-weight:700;margin-top:2px}
  .row{display:flex;justify-content:space-between;align-items:center;gap:8px;padding:7px 0;border-bottom:1px solid var(--line)}
  .row:last-child{border-bottom:0}
  .mono{font-family:ui-monospace,SFMono-Regular,Consolas,monospace;word-break:break-all}
  .small{font-size:12px;color:var(--muted)}
  input[type=range]{width:130px;accent-color:var(--accent)}
  .sec{font-size:12px;font-weight:700;color:var(--muted);text-transform:uppercase;margin:10px 0 6px;letter-spacing:.04em}
  .sec:first-child{margin-top:0}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <h1>Gate QR Camera Monitor</h1>
    <div class="badges">
      <span id="bConn" class="badge warn">MENGHUBUNGKAN...</span>
      <span id="bTrack" class="badge">TRACK: SEARCH</span>
      <span id="bGate" class="badge">GERBANG: TERTUTUP</span>
    </div>
  </header>

  <div class="grid">
    <div class="card">
      <div class="video-box">
        <img id="stream" alt="Live Camera Stream">
        <div id="streamOff" class="video-off" style="display:none">Stream dijeda. Klik <b>Resume Stream</b> untuk melihat kamera lagi.</div>
      </div>
      <div class="toolbar">
        <button id="btnStream" class="primary" onclick="toggleStream()">Pause Stream</button>
        <button id="btnOverlay" class="active" onclick="toggleOverlay()">Overlay: ON</button>
        <button onclick="downloadSnap()">Snapshot</button>
        <button onclick="openVlcHint()">URL Stream</button>
      </div>
      <div id="streamInfo" class="small" style="margin-top:8px"></div>
    </div>

    <div class="card">
      <div class="sec">Metrik Real-Time</div>
      <div class="kpis">
        <div class="kpi"><div class="lbl">Video FPS</div><div id="kVfps" class="val">-</div></div>
        <div class="kpi"><div class="lbl">Scan FPS</div><div id="kFps" class="val">-</div></div>
        <div class="kpi"><div class="lbl">Focus Score</div><div id="kFocus" class="val">-</div></div>
        <div class="kpi"><div class="lbl">PX / Module</div><div id="kPpm" class="val">-</div></div>
        <div class="kpi"><div class="lbl">Exposure (AE)</div><div id="kAe" class="val">-</div></div>
        <div class="kpi"><div class="lbl">Wi-Fi RSSI</div><div id="kRssi" class="val">-</div></div>
        <div class="kpi"><div class="lbl">Scan / OK / Tolak</div><div id="kCnt" class="val">-</div></div>
      </div>

      <div class="sec">QR Terakhir</div>
      <div class="kpi" style="margin-bottom:10px">
        <div class="small">Kode: <span id="lQr" class="mono" style="color:var(--text)">-</span></div>
        <div class="small" style="margin-top:4px">Keputusan: <b id="lDec">-</b> | HTTP: <b id="lHttp">-</b> | <span id="lAge">-</span></div>
        <div class="small" style="margin-top:4px">Error Terakhir: <span id="lErr" class="mono">-</span></div>
      </div>

      <div class="sec">Kontrol Kamera &amp; Gerbang</div>
      <div class="toolbar" style="margin:0 0 8px">
        <button class="ok" onclick="sendCmd('open')">Buka Gerbang</button>
        <button onclick="sendCmd('beep')">Tes Buzzer</button>
        <button onclick="sendCmd('reset')">Reset Tracker</button>
      </div>

      <div class="row">
        <span>Exposure (AE Level)</span>
        <select id="selAe" onchange="setAe(this.value)">
          <option value="auto">Auto Cycle</option>
          <option value="-2">-2 (HP sangat terang)</option>
          <option value="-1">-1 (HP terang)</option>
          <option value="0">0 (Normal)</option>
          <option value="1">+1 (Ruang redup)</option>
          <option value="2">+2 (Sangat redup)</option>
        </select>
      </div>
      <div class="row">
        <span>Orientasi Sensor</span>
        <div style="display:flex;gap:6px">
          <button id="btnVflip" onclick="toggleFlip('vflip')">VFlip: -</button>
          <button id="btnHmirror" onclick="toggleFlip('hmirror')">HMirror: -</button>
        </div>
      </div>
      <div class="row">
        <span>Kualitas JPEG (<b id="qVal">75</b>)</span>
        <input id="qRange" type="range" min="40" max="90" step="5" value="75" onchange="setQuality(this.value)" oninput="document.getElementById('qVal').textContent=this.value">
      </div>
      <div class="row small">
        <span>Resolusi Capture / Stream</span>
        <span id="lRes" class="mono">-</span>
      </div>
      <div class="row small">
        <span>Heap / PSRAM / Uptime</span>
        <span id="lMem" class="mono">-</span>
      </div>
    </div>
  </div>
</div>

<script>
const streamHost = location.hostname;
const streamUrl = `http://${streamHost}:81/stream`;
const img = document.getElementById('stream');
const streamOff = document.getElementById('streamOff');
let streaming = true;
let curOverlay = 1;
let curVflip = 1;
let curHmirror = 0;

function startStream(){
  img.style.display = 'block';
  streamOff.style.display = 'none';
  img.src = `${streamUrl}?t=${Date.now()}`;
  streaming = true;
  document.getElementById('btnStream').textContent = 'Pause Stream';
}
function stopStream(){
  img.src = '';
  img.style.display = 'none';
  streamOff.style.display = 'block';
  streaming = false;
  document.getElementById('btnStream').textContent = 'Resume Stream';
}
function toggleStream(){ streaming ? stopStream() : startStream(); }

img.onerror = () => {
  if (streaming) setTimeout(() => { if (streaming) img.src = `${streamUrl}?t=${Date.now()}`; }, 1500);
};

function openVlcHint(){
  document.getElementById('streamInfo').innerHTML =
    `Direct MJPEG (VLC / Browser): <span class="mono">${streamUrl}</span> | Snapshot: <span class="mono">http://${streamHost}/capture</span>`;
}

async function sendCmd(cmd, val){
  const q = val !== undefined ? `&val=${encodeURIComponent(val)}` : '';
  try { await fetch(`/action?cmd=${encodeURIComponent(cmd)}${q}`, {cache:'no-store'}); } catch(e){}
  pollStatus();
}
function toggleOverlay(){ sendCmd('overlay', curOverlay ? 0 : 1); }
function setAe(v){ sendCmd('ae', v); }
function toggleFlip(which){
  if (which === 'vflip') sendCmd('vflip', curVflip ? 0 : 1);
  else sendCmd('hmirror', curHmirror ? 0 : 1);
}
function setQuality(v){ sendCmd('quality', v); }
function downloadSnap(){
  const a = document.createElement('a');
  a.href = `/capture?t=${Date.now()}`;
  a.download = `gate-cam-${Date.now()}.jpg`;
  a.click();
}

function fmtUptime(s){
  const h = Math.floor(s/3600), m = Math.floor((s%3600)/60), sec = s%60;
  return `${h}j ${m}m ${sec}d`;
}

async function pollStatus(){
  const bConn = document.getElementById('bConn');
  try {
    const r = await fetch('/status', {cache:'no-store'});
    if (!r.ok) throw new Error('HTTP ' + r.status);
    const d = await r.json();
    bConn.textContent = `ONLINE (${d.clients} viewer)`;
    bConn.className = 'badge ok';

    const bTrack = document.getElementById('bTrack');
    bTrack.textContent = d.trackActive ? `TRACK: LOCKED (${d.trackSpan}px)` : 'TRACK: SEARCH';
    bTrack.className = d.trackActive ? 'badge ok' : 'badge';

    const bGate = document.getElementById('bGate');
    bGate.textContent = d.gateOpen ? 'GERBANG: TERBUKA' : 'GERBANG: TERTUTUP';
    bGate.className = d.gateOpen ? 'badge warn' : 'badge';

    document.getElementById('kVfps').textContent = d.streamFps.toFixed(1);
    document.getElementById('kFps').textContent = d.fps.toFixed(1);
    document.getElementById('kFocus').textContent = d.focus.toFixed(1);
    document.getElementById('kPpm').textContent = d.pxPerModule > 0 ? d.pxPerModule.toFixed(1) : '-';
    document.getElementById('kAe').textContent = `${d.aeLevel} (${d.aeAuto ? 'Auto' : 'Man'})`;
    document.getElementById('kRssi').textContent = `${d.rssi} dBm`;
    document.getElementById('kCnt').textContent = `${d.totalScans}/${d.totalAccepted}/${d.totalDenied}`;

    document.getElementById('lQr').textContent = d.lastQr || '-';
    document.getElementById('lDec').textContent = d.lastDecision;
    document.getElementById('lHttp').textContent = d.lastHttpStatus || '-';
    document.getElementById('lAge').textContent = d.lastQrAgeSec >= 0 ? `${d.lastQrAgeSec}s lalu` : 'belum ada';
    document.getElementById('lErr').textContent = d.lastError || '-';
    document.getElementById('lRes').textContent = `${d.frameW}x${d.frameH} / ${d.previewW}x${d.previewH}`;
    document.getElementById('lMem').textContent =
      `${Math.round(d.freeHeap/1024)}K / ${Math.round(d.freePsram/1024)}K / ${fmtUptime(d.uptimeSec)}`;

    curOverlay = d.overlay ? 1 : 0;
    const bOv = document.getElementById('btnOverlay');
    bOv.textContent = `Overlay: ${curOverlay ? 'ON' : 'OFF'}`;
    bOv.className = curOverlay ? 'active' : '';

    curVflip = d.vflip ? 1 : 0;
    curHmirror = d.hmirror ? 1 : 0;
    document.getElementById('btnVflip').textContent = `VFlip: ${curVflip ? 'ON' : 'OFF'}`;
    document.getElementById('btnVflip').className = curVflip ? 'active' : '';
    document.getElementById('btnHmirror').textContent = `HMirror: ${curHmirror ? 'ON' : 'OFF'}`;
    document.getElementById('btnHmirror').className = curHmirror ? 'active' : '';

    const selAe = document.getElementById('selAe');
    const targetAeVal = d.aeAuto ? 'auto' : String(d.aeLevel);
    if (document.activeElement !== selAe) selAe.value = targetAeVal;
    const qr = document.getElementById('qRange');
    if (document.activeElement !== qr) {
      qr.value = d.quality;
      document.getElementById('qVal').textContent = d.quality;
    }
  } catch (e) {
    bConn.textContent = 'TERPUTUS';
    bConn.className = 'badge err';
  }
}

window.addEventListener('beforeunload', () => { img.src = ''; });
openVlcHint();
startStream();
pollStatus();
setInterval(pollStatus, 500);
</script>
</body>
</html>
)rawliteral";

// ==================== HELPER FUNCTIONS ====================
void beep(int durationMs, int count = 1) {
  for (int i = 0; i < count; i++) {
    digitalWrite(BUZZER_PIN, BUZZER_ON);
    delay(durationMs);
    digitalWrite(BUZZER_PIN, BUZZER_OFF);
    if (i < count - 1) {
      delay(80);
    }
  }
}

void openGate() {
  beep(120);
  gateServo.write(GATE_OPEN_ANGLE);
  portENTER_CRITICAL(&gateMux);
  gateIsOpen = true;
  gateCloseAt = millis() + GATE_OPEN_DURATION_MS;
  portEXIT_CRITICAL(&gateMux);
}

void updateGate() {
  bool shouldClose = false;
  portENTER_CRITICAL(&gateMux);
  if (gateIsOpen && static_cast<long>(millis() - gateCloseAt) >= 0) {
    gateIsOpen = false;
    shouldClose = true;
  }
  portEXIT_CRITICAL(&gateMux);

  if (shouldClose) {
    gateServo.write(GATE_CLOSED_ANGLE);
  }
}

void denyGate() {
  beep(160, 3);
}

String escapeJsonString(const String& value) {
  String escaped;
  escaped.reserve(value.length() + 8);
  const char hex[] = "0123456789ABCDEF";
  for (size_t i = 0; i < value.length(); i++) {
    const unsigned char c = static_cast<unsigned char>(value[i]);
    if (c == '"' || c == '\\') {
      escaped += '\\';
      escaped += static_cast<char>(c);
    } else if (c < 0x20) {
      escaped += "\\u00";
      escaped += hex[c >> 4];
      escaped += hex[c & 0x0F];
    } else {
      escaped += static_cast<char>(c);
    }
  }
  return escaped;
}

static inline void setPixelClamped(uint8_t* buf, int w, int h, int x, int y, uint8_t val) {
  if (x >= 0 && x < w && y >= 0 && y < h) {
    buf[static_cast<size_t>(y) * w + x] = val;
  }
}

static void drawRectOutline(uint8_t* buf, int w, int h,
                            int x0, int y0, int x1, int y1,
                            uint8_t val, bool dashed = false) {
  if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
  if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
  x0 = constrain(x0, 0, w - 1);
  x1 = constrain(x1, 0, w - 1);
  y0 = constrain(y0, 0, h - 1);
  y1 = constrain(y1, 0, h - 1);

  for (int x = x0; x <= x1; x++) {
    if (dashed && ((x - x0) & 4)) continue;
    buf[static_cast<size_t>(y0) * w + x] = val;
    buf[static_cast<size_t>(y1) * w + x] = val;
  }
  for (int y = y0; y <= y1; y++) {
    if (dashed && ((y - y0) & 4)) continue;
    buf[static_cast<size_t>(y) * w + x0] = val;
    buf[static_cast<size_t>(y) * w + x1] = val;
  }
}

static void drawCornerBrackets(uint8_t* buf, int w, int h,
                               int x0, int y0, int x1, int y1, int len) {
  if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
  if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
  const int blen = max(6, min(len, min(x1 - x0, y1 - y0) / 3));
  for (int i = 0; i <= blen; i++) {
    // Inner white + outer black stroke so brackets remain visible on any background
    setPixelClamped(buf, w, h, x0 + i, y0, 255);
    setPixelClamped(buf, w, h, x0 + i, y0 - 1, 0);
    setPixelClamped(buf, w, h, x0, y0 + i, 255);
    setPixelClamped(buf, w, h, x0 - 1, y0 + i, 0);

    setPixelClamped(buf, w, h, x1 - i, y0, 255);
    setPixelClamped(buf, w, h, x1 - i, y0 - 1, 0);
    setPixelClamped(buf, w, h, x1, y0 + i, 255);
    setPixelClamped(buf, w, h, x1 + 1, y0 + i, 0);

    setPixelClamped(buf, w, h, x0 + i, y1, 255);
    setPixelClamped(buf, w, h, x0 + i, y1 + 1, 0);
    setPixelClamped(buf, w, h, x0, y1 - i, 255);
    setPixelClamped(buf, w, h, x0 - 1, y1 - i, 0);

    setPixelClamped(buf, w, h, x1 - i, y1, 255);
    setPixelClamped(buf, w, h, x1 - i, y1 + 1, 0);
    setPixelClamped(buf, w, h, x1, y1 - i, 255);
    setPixelClamped(buf, w, h, x1 + 1, y1 - i, 0);
  }
}

static bool isPreviewWanted() {
  const int clients = __atomic_load_n(&activeStreamClients, __ATOMIC_SEQ_CST);
  return (clients > 0) || (millis() - lastCaptureReqAt < 2500);
}

static void publishPreviewFrame(const camera_fb_t* frame) {
  if (!isPreviewWanted() || previewGray == nullptr || previewMutex == nullptr) {
    return;
  }
  if (xSemaphoreTake(previewMutex, 0) != pdTRUE) {
    return;  // Web server is currently encoding previous frame; skip so scan never stalls
  }

  const int srcW = static_cast<int>(frame->width);
  const int srcH = static_cast<int>(frame->height);
  const int dstW = min(srcW / 2, previewCapW);
  const int dstH = min(srcH / 2, previewCapH);

  if (dstW * 2 == srcW && dstH * 2 == srcH) {
    for (int dy = 0; dy < dstH; dy++) {
      const uint8_t* r0 = frame->buf + static_cast<size_t>(dy * 2) * srcW;
      const uint8_t* r1 = r0 + srcW;
      uint8_t* out = previewGray + static_cast<size_t>(dy) * dstW;
      for (int dx = 0; dx < dstW; dx++) {
        const int sx = dx * 2;
        out[dx] = static_cast<uint8_t>(
            (static_cast<uint32_t>(r0[sx]) + r0[sx + 1] +
             r1[sx] + r1[sx + 1] + 2) >> 2);
      }
    }
  } else {
    for (int dy = 0; dy < dstH; dy++) {
      const int sy = (dy * srcH) / dstH;
      const uint8_t* row = frame->buf + static_cast<size_t>(sy) * srcW;
      uint8_t* out = previewGray + static_cast<size_t>(dy) * dstW;
      for (int dx = 0; dx < dstW; dx++) {
        out[dx] = row[(dx * srcW) / dstW];
      }
    }
  }

  if (showOverlay) {
    // Center aiming crosshair
    const int cx = dstW / 2;
    const int cy = dstH / 2;
    for (int d = -12; d <= 12; d++) {
      if (abs(d) <= 2) continue;
      setPixelClamped(previewGray, dstW, dstH, cx + d, cy, 255);
      setPixelClamped(previewGray, dstW, dstH, cx + d, cy + 1, 0);
      setPixelClamped(previewGray, dstW, dstH, cx, cy + d, 255);
      setPixelClamped(previewGray, dstW, dstH, cx + 1, cy + d, 0);
    }

    const float scaleX = static_cast<float>(dstW) / static_cast<float>(srcW);
    const float scaleY = static_cast<float>(dstH) / static_cast<float>(srcH);

    if (millis() - lastOverlayAt < TRACKER_HOLD_MS) {
      if (lastOverlayRoiValid && lastOverlayRoi.w > 0 && lastOverlayRoi.h > 0) {
        drawRectOutline(previewGray, dstW, dstH,
                        static_cast<int>(lastOverlayRoi.x * scaleX),
                        static_cast<int>(lastOverlayRoi.y * scaleY),
                        static_cast<int>((lastOverlayRoi.x + lastOverlayRoi.w) * scaleX),
                        static_cast<int>((lastOverlayRoi.y + lastOverlayRoi.h) * scaleY),
                        255, true);
      }
      if (lastOverlayBox.valid) {
        const int bx0 = static_cast<int>(lastOverlayBox.minX * scaleX);
        const int by0 = static_cast<int>(lastOverlayBox.minY * scaleY);
        const int bx1 = static_cast<int>(lastOverlayBox.maxX * scaleX);
        const int by1 = static_cast<int>(lastOverlayBox.maxY * scaleY);
        drawRectOutline(previewGray, dstW, dstH, bx0, by0, bx1, by1, 255, false);
        drawRectOutline(previewGray, dstW, dstH, bx0 - 1, by0 - 1, bx1 + 1, by1 + 1, 0, false);
        drawCornerBrackets(previewGray, dstW, dstH, bx0, by0, bx1, by1, 16);
      }
    }
  }

  previewWidth = dstW;
  previewHeight = dstH;
  previewReady = true;
  previewEverWritten = true;
  xSemaphoreGive(previewMutex);
}

// ==================== CAMERA INITIALIZATION ====================
bool initializeCamera() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
#else
  config.pin_sscb_sda = SIOD_GPIO_NUM;
  config.pin_sscb_scl = SIOC_GPIO_NUM;
#endif
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_GRAYSCALE;
  config.frame_size = QR_FRAME_SIZE_NO_PSRAM;
  config.jpeg_quality = 12;
  config.fb_count = 1;

  const bool hasPsram = psramFound();
  if (hasPsram) {
    Serial.println("PSRAM found; using 4 frame buffers.");
    config.frame_size = QR_FRAME_SIZE_PSRAM;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.fb_count = 4;  // filling + preview + waiting + decoder
    config.grab_mode = CAMERA_GRAB_LATEST;
    previewCapW = 512;
    previewCapH = 384;
  } else {
    Serial.println("PSRAM not found; using VGA native capture + 320x240 preview/decode.");
    config.fb_location = CAMERA_FB_IN_DRAM;
    config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
    previewCapW = 320;
    previewCapH = 240;
  }

  const esp_err_t cameraError = esp_camera_init(&config);
  if (cameraError != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x\n", cameraError);
    return false;
  }

  sensor_t* cameraSensor = esp_camera_sensor_get();
  if (cameraSensor != nullptr) {
    Serial.printf("Camera sensor PID: 0x%x\n", cameraSensor->id.PID);
    if (cameraSensor->id.PID == OV3660_PID) {
      currentVflip = 1;
      currentHmirror = 0;
      cameraSensor->set_vflip(cameraSensor, currentVflip);
      cameraSensor->set_hmirror(cameraSensor, currentHmirror);
      cameraSensor->set_brightness(cameraSensor, 0);
      cameraSensor->set_saturation(cameraSensor, -2);
      if (cameraSensor->set_sharpness != nullptr) {
        cameraSensor->set_sharpness(cameraSensor, 2);
      }
    } else {
      currentVflip = 0;
      currentHmirror = 0;
      cameraSensor->set_brightness(cameraSensor, 0);
    }

    currentAeLevel = AE_LEVELS[aeLevelIndex];
    cameraSensor->set_contrast(cameraSensor, 1);
    cameraSensor->set_whitebal(cameraSensor, 1);
    cameraSensor->set_gain_ctrl(cameraSensor, 1);
    cameraSensor->set_exposure_ctrl(cameraSensor, 1);
    cameraSensor->set_aec2(cameraSensor, 1);
    cameraSensor->set_gainceiling(cameraSensor, GAINCEILING_8X);
    cameraSensor->set_ae_level(cameraSensor, currentAeLevel);
    cameraSensor->set_special_effect(cameraSensor, 0);
    cameraSensor->set_wb_mode(cameraSensor, 0);
    cameraSensor->set_lenc(cameraSensor, 1);
    cameraSensor->set_bpc(cameraSensor, 1);
    cameraSensor->set_wpc(cameraSensor, 1);
  }

  // Allocate preview buffer for Web Monitoring
  const size_t previewBytes = static_cast<size_t>(previewCapW) * static_cast<size_t>(previewCapH);
  if (hasPsram) {
    previewGray = static_cast<uint8_t*>(heap_caps_malloc(previewBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  if (previewGray == nullptr) {
    previewGray = static_cast<uint8_t*>(malloc(previewBytes));
  }
  if (previewGray == nullptr) {
    Serial.println("Warning: preview buffer allocation failed; web video disabled.");
  }
  streamGray = static_cast<uint8_t*>(hasPsram ? ps_malloc(previewBytes) : malloc(previewBytes));

  for (int i = 0; i < 8; i++) {
    camera_fb_t* warmup = esp_camera_fb_get();
    if (warmup != nullptr) {
      esp_camera_fb_return(warmup);
    }
    delay(40);
  }

  qrDecoder = quirc_new();
  if (qrDecoder == nullptr) {
    Serial.println("Failed to allocate QR decoder.");
    esp_camera_deinit();
    return false;
  }

  return true;
}

static void applyPendingControls() {
  if (pendingManualOpen) {
    pendingManualOpen = false;
    Serial.println("[WEB] Manual gate open");
    openGate();
  }
  if (pendingBeep) {
    pendingBeep = false;
    Serial.println("[WEB] Test buzzer");
    beep(100, 1);
  }
  if (pendingResetTracker) {
    pendingResetTracker = false;
    tracker.active = false;
    lastOverlayBox.valid = false;
    lastOverlayRoiValid = false;
    Serial.println("[WEB] Tracker reset");
  }

  sensor_t* s = esp_camera_sensor_get();
  if (s != nullptr) {
    if (pendingApplyAe) {
      pendingApplyAe = false;
      aeAutoMode = pendingAeAutoVal;
      if (!aeAutoMode) {
        currentAeLevel = constrain(pendingAeLevelVal, -2, 2);
        s->set_ae_level(s, currentAeLevel);
      }
      Serial.printf("[WEB] AE mode: %s (level=%d)\n", aeAutoMode ? "AUTO" : "MANUAL", currentAeLevel);
    }
    if (pendingApplyVflip) {
      pendingApplyVflip = false;
      currentVflip = pendingVflipVal ? 1 : 0;
      s->set_vflip(s, currentVflip);
      Serial.printf("[WEB] VFlip=%d\n", currentVflip);
    }
    if (pendingApplyHmirror) {
      pendingApplyHmirror = false;
      currentHmirror = pendingHmirrorVal ? 1 : 0;
      s->set_hmirror(s, currentHmirror);
      Serial.printf("[WEB] HMirror=%d\n", currentHmirror);
    }
  }
}

static void updateAdaptiveExposure() {
  if (!aeAutoMode) return;
  const unsigned long now = millis();
  if (now - lastCandidateSeenAt < 2500) return;
  if (now - lastAeStepAt < AE_CYCLE_INTERVAL_MS) return;

  lastAeStepAt = now;
  aeLevelIndex = (aeLevelIndex + 1) % AE_LEVEL_COUNT;
  currentAeLevel = AE_LEVELS[aeLevelIndex];

  sensor_t* s = esp_camera_sensor_get();
  if (s != nullptr) {
    s->set_ae_level(s, currentAeLevel);
  }
}

// ==================== QR DECODING PIPELINE ====================
static void transposeCode(const struct quirc_code& in, struct quirc_code& out) {
  memcpy(&out, &in, sizeof(out));
  memset(out.cell_bitmap, 0, sizeof(out.cell_bitmap));
  for (int y = 0; y < in.size; y++) {
    for (int x = 0; x < in.size; x++) {
      const int src = x * in.size + y;
      const int dst = y * in.size + x;
      if (in.cell_bitmap[src >> 3] & (1 << (src & 7))) {
        out.cell_bitmap[dst >> 3] |= (1 << (dst & 7));
      }
    }
  }
}

static float focusScoreNative(const camera_fb_t* frame, const NativeBox& box) {
  if (!box.valid) return 0.0f;
  const int w = static_cast<int>(frame->width);
  const int h = static_cast<int>(frame->height);
  const int minX = max(box.minX, 1);
  const int minY = max(box.minY, 1);
  const int maxX = min(box.maxX, w - 2);
  const int maxY = min(box.maxY, h - 2);
  if (maxX <= minX || maxY <= minY) return 0.0f;

  long sum = 0;
  long count = 0;
  for (int y = minY; y <= maxY; y += 2) {
    const uint8_t* row = frame->buf + static_cast<size_t>(y) * w;
    for (int x = minX; x <= maxX; x += 2) {
      sum += abs(static_cast<int>(row[x]) - static_cast<int>(row[x - 1]));
      sum += abs(static_cast<int>(row[x]) - static_cast<int>(row[x - w]));
      count++;
    }
  }
  return count > 0 ? static_cast<float>(sum) / static_cast<float>(count) : 0.0f;
}

static bool payloadToString(String& code) {
  if (qrDataBuffer.payload_len <= 0 ||
      qrDataBuffer.payload_len > static_cast<int>(sizeof(qrDataBuffer.payload))) {
    return false;
  }
  code = "";
  code.reserve(qrDataBuffer.payload_len);
  for (int i = 0; i < qrDataBuffer.payload_len; i++) {
    code += static_cast<char>(qrDataBuffer.payload[i]);
  }
  code.trim();
  return code.length() > 0;
}

static FrameRoi makeAspectLockedRoi(float cx, float cy, int desiredH,
                                    int srcW, int srcH, int dstW, int dstH) {
  const int maxH = min(srcH, (srcW * dstH) / dstW);
  const int minH = min(144, maxH);
  int h = constrain(desiredH, minH, maxH);
  int w = (h * dstW) / dstH;
  if (w > srcW) {
    w = srcW;
    h = (w * dstH) / dstW;
  }
  int x = constrain(static_cast<int>(cx) - w / 2, 0, srcW - w);
  int y = constrain(static_cast<int>(cy) - h / 2, 0, srcH - h);
  return {x, y, w, h};
}

static void resampleRoiToBuffer(const uint8_t* src, int srcW, int srcH,
                                const FrameRoi& roi,
                                uint8_t* dst, int dstW, int dstH) {
  if (roi.w == dstW && roi.h == dstH) {
    for (int y = 0; y < dstH; y++) {
      memcpy(dst + static_cast<size_t>(y) * dstW,
             src + static_cast<size_t>(roi.y + y) * srcW + roi.x,
             dstW);
    }
    return;
  }

  if (roi.w == dstW * 2 && roi.h == dstH * 2) {
    for (int dy = 0; dy < dstH; dy++) {
      const uint8_t* r0 = src + static_cast<size_t>(roi.y + dy * 2) * srcW + roi.x;
      const uint8_t* r1 = r0 + srcW;
      uint8_t* out = dst + static_cast<size_t>(dy) * dstW;
      for (int dx = 0; dx < dstW; dx++) {
        const int sx = dx * 2;
        out[dx] = static_cast<uint8_t>(
            (static_cast<uint32_t>(r0[sx]) + r0[sx + 1] +
             r1[sx] + r1[sx + 1] + 2) >> 2);
      }
    }
    return;
  }

  const uint32_t stepX = (static_cast<uint32_t>(max(roi.w - 1, 1)) << 16) /
                         static_cast<uint32_t>(max(dstW - 1, 1));
  const uint32_t stepY = (static_cast<uint32_t>(max(roi.h - 1, 1)) << 16) /
                         static_cast<uint32_t>(max(dstH - 1, 1));

  uint32_t fy = 0;
  for (int dy = 0; dy < dstH; dy++, fy += stepY) {
    const int sy0 = min(roi.y + static_cast<int>(fy >> 16), srcH - 1);
    const int sy1 = min(sy0 + 1, srcH - 1);
    const uint32_t wy = (fy >> 8) & 0xFF;
    const uint32_t iwy = 256 - wy;

    const uint8_t* r0 = src + static_cast<size_t>(sy0) * srcW;
    const uint8_t* r1 = src + static_cast<size_t>(sy1) * srcW;
    uint8_t* out = dst + static_cast<size_t>(dy) * dstW;

    uint32_t fx = 0;
    for (int dx = 0; dx < dstW; dx++, fx += stepX) {
      const int sx0 = min(roi.x + static_cast<int>(fx >> 16), srcW - 1);
      const int sx1 = min(sx0 + 1, srcW - 1);
      const uint32_t wx = (fx >> 8) & 0xFF;
      const uint32_t iwx = 256 - wx;

      const uint32_t top = static_cast<uint32_t>(r0[sx0]) * iwx +
                           static_cast<uint32_t>(r0[sx1]) * wx;
      const uint32_t bot = static_cast<uint32_t>(r1[sx0]) * iwx +
                           static_cast<uint32_t>(r1[sx1]) * wx;
      out[dx] = static_cast<uint8_t>((top * iwy + bot * wy + 32768) >> 16);
    }
  }
}

static RoiTransform fillPaddedCloseUp(const uint8_t* src, int srcW, int srcH,
                                      uint8_t* dst, int dstW, int dstH) {
  memset(dst, 255, static_cast<size_t>(dstW) * dstH);
  const int subW = dstW / 2;
  const int subH = dstH / 2;
  const int offX = (dstW - subW) / 2;
  const int offY = (dstH - subH) / 2;

  const uint32_t stepX = (static_cast<uint32_t>(max(srcW - 1, 1)) << 16) /
                         static_cast<uint32_t>(max(subW - 1, 1));
  const uint32_t stepY = (static_cast<uint32_t>(max(srcH - 1, 1)) << 16) /
                         static_cast<uint32_t>(max(subH - 1, 1));

  uint32_t fy = 0;
  for (int dy = 0; dy < subH; dy++, fy += stepY) {
    const int sy0 = min(static_cast<int>(fy >> 16), srcH - 2);
    const uint8_t* r0 = src + static_cast<size_t>(sy0) * srcW;
    const uint8_t* r1 = r0 + srcW;
    uint8_t* out = dst + static_cast<size_t>(offY + dy) * dstW + offX;

    uint32_t fx = 0;
    for (int dx = 0; dx < subW; dx++, fx += stepX) {
      const int sx0 = min(static_cast<int>(fx >> 16), srcW - 2);
      out[dx] = static_cast<uint8_t>(
          (static_cast<uint32_t>(r0[sx0]) + r0[sx0 + 1] +
           r1[sx0] + r1[sx0 + 1] + 2) >> 2);
    }
  }

  RoiTransform xform;
  xform.dstOffX = offX;
  xform.dstOffY = offY;
  xform.dstActW = subW;
  xform.dstActH = subH;
  xform.srcRoi = {0, 0, srcW, srcH};
  return xform;
}

static void stretchContrast(uint8_t* buf, size_t len) {
  uint32_t hist[256] = {0};
  size_t samples = 0;
  for (size_t i = 0; i < len; i += 4) {
    hist[buf[i]]++;
    samples++;
  }
  if (samples < 64) return;

  const uint32_t lowCut = samples / 50;
  const uint32_t highCut = samples - lowCut;
  uint32_t acc = 0;
  int pLow = 0;
  int pHigh = 255;
  for (int i = 0; i < 256; i++) {
    acc += hist[i];
    if (acc >= lowCut) { pLow = i; break; }
  }
  acc = 0;
  for (int i = 0; i < 256; i++) {
    acc += hist[i];
    if (acc >= highCut) { pHigh = i; break; }
  }

  const int range = pHigh - pLow;
  if (range < 18 || range > 235) return;

  uint8_t lut[256];
  for (int i = 0; i < 256; i++) {
    lut[i] = static_cast<uint8_t>(constrain(((i - pLow) * 255) / range, 0, 255));
  }
  for (size_t i = 0; i < len; i++) {
    buf[i] = lut[buf[i]];
  }
}

static void invertBuffer(uint8_t* buf, size_t len) {
  for (size_t i = 0; i < len; i++) {
    buf[i] = static_cast<uint8_t>(255 - buf[i]);
  }
}

static void findQrSaliencyPeaks(const uint8_t* buf, int w, int h,
                                float& peak1X, float& peak1Y,
                                float& peak2X, float& peak2Y) {
  static const int COLS = 16;
  static const int ROWS = 12;
  uint32_t cellScore[ROWS][COLS];

  const int cellW = w / COLS;
  const int cellH = h / ROWS;
  const int step = 4;

  for (int gy = 0; gy < ROWS; gy++) {
    const int y0 = gy * cellH + step;
    const int y1 = min((gy + 1) * cellH, h);
    for (int gx = 0; gx < COLS; gx++) {
      const int x0 = gx * cellW + step;
      const int x1 = min((gx + 1) * cellW, w);
      uint32_t gradH = 0;
      uint32_t gradV = 0;
      uint8_t minP = 255;
      uint8_t maxP = 0;

      for (int y = y0; y < y1; y += step) {
        const uint8_t* row = buf + static_cast<size_t>(y) * w;
        const uint8_t* rowUp = row - static_cast<size_t>(step) * w;
        for (int x = x0; x < x1; x += step) {
          const uint8_t p = row[x];
          if (p < minP) minP = p;
          if (p > maxP) maxP = p;
          gradH += static_cast<uint32_t>(abs(static_cast<int>(p) - static_cast<int>(row[x - step])));
          gradV += static_cast<uint32_t>(abs(static_cast<int>(p) - static_cast<int>(rowUp[x])));
        }
      }
      cellScore[gy][gx] = (maxP - minP >= 35) ? min(gradH, gradV) : 0;
    }
  }

  uint32_t best1 = 0;
  int b1x = COLS / 2, b1y = ROWS / 2;
  for (int gy = 0; gy < ROWS - 1; gy++) {
    for (int gx = 0; gx < COLS - 1; gx++) {
      const uint32_t s = cellScore[gy][gx] + cellScore[gy][gx + 1] +
                         cellScore[gy + 1][gx] + cellScore[gy + 1][gx + 1];
      if (s > best1) { best1 = s; b1x = gx; b1y = gy; }
    }
  }

  uint32_t best2 = 0;
  int b2x = COLS / 2, b2y = ROWS / 2;
  for (int gy = 0; gy < ROWS - 1; gy++) {
    for (int gx = 0; gx < COLS - 1; gx++) {
      if (abs(gx - b1x) <= 2 && abs(gy - b1y) <= 2) continue;
      const uint32_t s = cellScore[gy][gx] + cellScore[gy][gx + 1] +
                         cellScore[gy + 1][gx] + cellScore[gy + 1][gx + 1];
      if (s > best2) { best2 = s; b2x = gx; b2y = gy; }
    }
  }

  peak1X = (b1x + 1.0f) * cellW;
  peak1Y = (b1y + 1.0f) * cellH;
  peak2X = (b2x + 1.0f) * cellW;
  peak2Y = (b2y + 1.0f) * cellH;
}

static NativeBox mapCornersToNative(const struct quirc_code& code,
                                    const RoiTransform& xform,
                                    int srcW, int srcH) {
  int minX = srcW, minY = srcH, maxX = 0, maxY = 0;
  const float scaleX = static_cast<float>(xform.srcRoi.w) / static_cast<float>(max(xform.dstActW, 1));
  const float scaleY = static_cast<float>(xform.srcRoi.h) / static_cast<float>(max(xform.dstActH, 1));

  for (int i = 0; i < 4; i++) {
    const int nx = static_cast<int>(xform.srcRoi.x + (code.corners[i].x - xform.dstOffX) * scaleX);
    const int ny = static_cast<int>(xform.srcRoi.y + (code.corners[i].y - xform.dstOffY) * scaleY);
    if (nx < minX) minX = nx;
    if (ny < minY) minY = ny;
    if (nx > maxX) maxX = nx;
    if (ny > maxY) maxY = ny;
  }

  NativeBox box;
  box.minX = constrain(minX, 0, srcW - 1);
  box.minY = constrain(minY, 0, srcH - 1);
  box.maxX = constrain(maxX, 0, srcW - 1);
  box.maxY = constrain(maxY, 0, srcH - 1);
  box.valid = (box.maxX > box.minX + 8) && (box.maxY > box.minY + 8);
  return box;
}

static void updateTracker(const NativeBox& box) {
  if (!box.valid) return;
  const float newCx = 0.5f * (box.minX + box.maxX);
  const float newCy = 0.5f * (box.minY + box.maxY);
  const float newSpan = static_cast<float>(max(box.maxX - box.minX, box.maxY - box.minY));

  if (!tracker.active) {
    tracker.cx = newCx;
    tracker.cy = newCy;
    tracker.span = newSpan;
  } else {
    tracker.cx = 0.75f * newCx + 0.25f * tracker.cx;
    tracker.cy = 0.75f * newCy + 0.25f * tracker.cy;
    tracker.span = 0.75f * newSpan + 0.25f * tracker.span;
  }
  tracker.active = true;
  tracker.lastSeenAt = millis();
  lastCandidateSeenAt = tracker.lastSeenAt;
}

static DecodePassResult runDecodePass(const camera_fb_t* frame,
                                      const FrameRoi& roi,
                                      bool closeUpPadded,
                                      bool applyContrast,
                                      bool applyInvert,
                                      String& decodedOut) {
  DecodePassResult result;
  const int srcW = static_cast<int>(frame->width);
  const int srcH = static_cast<int>(frame->height);

  uint8_t* dst = quirc_begin(qrDecoder, nullptr, nullptr);
  if (dst == nullptr) return result;

  RoiTransform xform;
  if (closeUpPadded) {
    xform = fillPaddedCloseUp(frame->buf, srcW, srcH, dst, qrWorkWidth, qrWorkHeight);
  } else {
    resampleRoiToBuffer(frame->buf, srcW, srcH, roi, dst, qrWorkWidth, qrWorkHeight);
    xform.dstOffX = 0;
    xform.dstOffY = 0;
    xform.dstActW = qrWorkWidth;
    xform.dstActH = qrWorkHeight;
    xform.srcRoi = roi;
  }

  const size_t workLen = static_cast<size_t>(qrWorkWidth) * static_cast<size_t>(qrWorkHeight);
  if (applyContrast) stretchContrast(dst, workLen);
  if (applyInvert) invertBuffer(dst, workLen);

  quirc_end(qrDecoder);

  const int qrCount = quirc_count(qrDecoder);
  for (int i = 0; i < qrCount; i++) {
    quirc_extract(qrDecoder, i, &qrCodeBuffer);
    const NativeBox nativeBox = mapCornersToNative(qrCodeBuffer, xform, srcW, srcH);

    quirc_decode_error_t err = quirc_decode(&qrCodeBuffer, &qrDataBuffer);
    bool mirrored = false;
    if (err != QUIRC_SUCCESS) {
      transposeCode(qrCodeBuffer, qrMirroredBuffer);
      if (quirc_decode(&qrMirroredBuffer, &qrDataBuffer) == QUIRC_SUCCESS) {
        err = QUIRC_SUCCESS;
        mirrored = true;
      }
    }

    if (err == QUIRC_SUCCESS && payloadToString(decodedOut)) {
      result.decoded = true;
      result.candidateFound = true;
      result.mirrored = mirrored;
      result.nativeBox = nativeBox;
      result.gridModules = qrCodeBuffer.size;
      updateTracker(nativeBox);
      return result;
    }

    if (!result.candidateFound && nativeBox.valid) {
      result.candidateFound = true;
      result.lastError = err;
      result.gridModules = qrCodeBuffer.size;
      result.nativeBox = nativeBox;
      updateTracker(nativeBox);
    }
  }
  return result;
}

// The caller owns the frame and returns it to the camera driver.
bool readQrCode(const camera_fb_t* frame, String& code) {
  if (frame->format != PIXFORMAT_GRAYSCALE) {
    return false;
  }

  const int srcW = static_cast<int>(frame->width);
  const int srcH = static_cast<int>(frame->height);
  if (frame->len < static_cast<size_t>(srcW) * static_cast<size_t>(srcH)) {
    return false;
  }

  const int targetW = min(srcW / 2, psramFound() ? 512 : 320);
  const int targetH = min(srcH / 2, psramFound() ? 384 : 240);
  if (qrWorkWidth != targetW || qrWorkHeight != targetH) {
    if (quirc_resize(qrDecoder, targetW, targetH) < 0) {
      return false;
    }
    qrWorkWidth = targetW;
    qrWorkHeight = targetH;
  }

  if (tracker.active && (millis() - tracker.lastSeenAt > TRACKER_HOLD_MS)) {
    tracker.active = false;
  }

  const FrameRoi fullRoi = {0, 0, srcW, srcH};
  DecodePassResult bestPass;
  FrameRoi activeRoi = fullRoi;
  bool activeRoiIsZoom = false;

  // 1. AUTO-TRACKER LOCK-ON
  if (tracker.active) {
    if (tracker.span > srcH * 0.68f) {
      bestPass = runDecodePass(frame, fullRoi, true, true, false, code);
    } else {
      activeRoi = makeAspectLockedRoi(tracker.cx, tracker.cy,
                                      static_cast<int>(tracker.span * 1.85f),
                                      srcW, srcH, qrWorkWidth, qrWorkHeight);
      activeRoiIsZoom = true;
      bestPass = runDecodePass(frame, activeRoi, false, true, false, code);
    }
  }

  // 2. FAST GLOBAL PASS (skipped when the tracker already sees the code)
  const bool trackerSawCode = bestPass.candidateFound;
  if (!bestPass.decoded && !trackerSawCode) {
    DecodePassResult globalPass = runDecodePass(frame, fullRoi, false, false, false, code);
    if (globalPass.decoded || (!bestPass.candidateFound && globalPass.candidateFound)) {
      bestPass = globalPass;
    }
  }

  // 3. RANGE-EXTENSION ROTATING PASS
  static int emptyFrames = 0;
  if (!bestPass.decoded && !bestPass.candidateFound && ++emptyFrames >= AUX_PASS_EVERY) {
    emptyFrames = 0;
    float p1x = srcW * 0.5f, p1y = srcH * 0.5f;
    float p2x = srcW * 0.5f, p2y = srcH * 0.5f;
    const int mode = auxPassCycle;
    auxPassCycle = (auxPassCycle + 1) % 6;

    if (mode == 0 || mode == 1 || mode == 4) {
      findQrSaliencyPeaks(frame->buf, srcW, srcH, p1x, p1y, p2x, p2y);
    }

    DecodePassResult auxPass;
    FrameRoi auxRoi = fullRoi;
    switch (mode) {
      case 0:
        auxRoi = makeAspectLockedRoi(p1x, p1y, qrWorkHeight, srcW, srcH, qrWorkWidth, qrWorkHeight);
        auxPass = runDecodePass(frame, auxRoi, false, true, false, code);
        activeRoi = auxRoi; activeRoiIsZoom = true;
        break;
      case 1:
        auxRoi = makeAspectLockedRoi(p1x, p1y, qrWorkHeight / 2, srcW, srcH, qrWorkWidth, qrWorkHeight);
        auxPass = runDecodePass(frame, auxRoi, false, true, false, code);
        activeRoi = auxRoi; activeRoiIsZoom = true;
        break;
      case 2:
        auxPass = runDecodePass(frame, fullRoi, true, true, false, code);
        break;
      case 3:
        auxRoi = makeAspectLockedRoi(srcW * 0.5f, srcH * 0.5f, qrWorkHeight, srcW, srcH, qrWorkWidth, qrWorkHeight);
        auxPass = runDecodePass(frame, auxRoi, false, true, false, code);
        activeRoi = auxRoi; activeRoiIsZoom = true;
        break;
      case 4:
        auxRoi = makeAspectLockedRoi(p2x, p2y, qrWorkHeight, srcW, srcH, qrWorkWidth, qrWorkHeight);
        auxPass = runDecodePass(frame, auxRoi, false, true, false, code);
        activeRoi = auxRoi; activeRoiIsZoom = true;
        break;
      case 5:
        auxPass = runDecodePass(frame, fullRoi, false, true, true, code);
        break;
    }
    if (auxPass.decoded || auxPass.candidateFound) {
      bestPass = auxPass;
    }
  }

  // 4. SAME-FRAME INSTANT REFINEMENT
  if (!bestPass.decoded && bestPass.candidateFound && bestPass.nativeBox.valid) {
    const float cx = 0.5f * (bestPass.nativeBox.minX + bestPass.nativeBox.maxX);
    const float cy = 0.5f * (bestPass.nativeBox.minY + bestPass.nativeBox.maxY);
    const int span = max(bestPass.nativeBox.maxX - bestPass.nativeBox.minX,
                         bestPass.nativeBox.maxY - bestPass.nativeBox.minY);

    DecodePassResult refinedPass;
    if (span > static_cast<int>(srcH * 0.68f)) {
      refinedPass = runDecodePass(frame, fullRoi, true, true, false, code);
    } else {
      activeRoi = makeAspectLockedRoi(cx, cy, static_cast<int>(span * 1.75f),
                                      srcW, srcH, qrWorkWidth, qrWorkHeight);
      activeRoiIsZoom = true;
      // After a tracker pass, retry without contrast stretch for variety
      refinedPass = runDecodePass(frame, activeRoi, false, !trackerSawCode, false, code);
    }
    if (refinedPass.decoded) {
      bestPass = refinedPass;
    }
  }

  // Hitung metrik fokus (untuk tuning lensa lewat website)
  float fScore = 0.0f;
  float pxMod = 0.0f;
  if (bestPass.candidateFound && bestPass.nativeBox.valid) {
    lastOverlayBox = bestPass.nativeBox;
    lastOverlayRoi = activeRoi;
    lastOverlayRoiValid = activeRoiIsZoom;
    lastOverlayAt = millis();
    fScore = focusScoreNative(frame, bestPass.nativeBox);
    const int span = max(bestPass.nativeBox.maxX - bestPass.nativeBox.minX,
                         bestPass.nativeBox.maxY - bestPass.nativeBox.minY);
    pxMod = static_cast<float>(span) / static_cast<float>(max(bestPass.gridModules, 1));
  } else {
    // Jika belum ada QR, tetap hitung fokus di kotak tengah supaya mudah memutar ring lensa
    NativeBox centerBox = {true, srcW / 3, srcH / 3, (srcW * 2) / 3, (srcH * 2) / 3};
    fScore = focusScoreNative(frame, centerBox);
  }

  // Update telemetry
  if (statsMutex != nullptr && xSemaphoreTake(statsMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
    gStats.frameW = srcW;
    gStats.frameH = srcH;
    gStats.previewW = previewWidth > 0 ? previewWidth : qrWorkWidth;
    gStats.previewH = previewHeight > 0 ? previewHeight : qrWorkHeight;
    gStats.aeLevel = currentAeLevel;
    gStats.aeAuto = aeAutoMode;
    gStats.vflip = currentVflip;
    gStats.hmirror = currentHmirror;
    gStats.trackActive = tracker.active;
    gStats.trackSpan = static_cast<int>(tracker.span);
    gStats.focusScore = fScore;
    if (bestPass.candidateFound) {
      gStats.pxPerModule = pxMod;
    }
    if (bestPass.decoded) {
      gStats.hasLastQr = true;
      gStats.lastQrAtMs = millis();
      strncpy(gStats.lastQrText, code.c_str(), sizeof(gStats.lastQrText) - 1);
      gStats.lastQrText[sizeof(gStats.lastQrText) - 1] = '\0';
      strncpy(gStats.lastErrorText, "-", sizeof(gStats.lastErrorText) - 1);
    } else if (bestPass.candidateFound) {
      snprintf(gStats.lastErrorText, sizeof(gStats.lastErrorText),
               "%s (grid=%d)", quirc_strerror(bestPass.lastError), bestPass.gridModules);
    }
    xSemaphoreGive(statsMutex);
  }

  if (bestPass.decoded) {
    if (bestPass.mirrored) {
      Serial.println("QR hanya terbaca mirror: tekan tombol VFlip/HMirror di website.");
    }
  } else if (bestPass.candidateFound &&
             (lastDecodeErrorLogAt == 0 || millis() - lastDecodeErrorLogAt >= 1000)) {
    Serial.printf("QR candidate failed: %s; grid=%d, %.1f px/mod, focus=%.1f, ae=%d\n",
                  quirc_strerror(bestPass.lastError), bestPass.gridModules,
                  pxMod, fScore, currentAeLevel);
    lastDecodeErrorLogAt = millis();
  }

  return bestPass.decoded;
}

// ==================== API GATE VALIDATION ====================
static int postScanOnce(const String& requestBody, String& responseBody) {
  apiHttp.setReuse(true);
  apiHttp.setConnectTimeout(4000);
  apiHttp.setTimeout(4000);

  if (!apiHttp.begin(apiClient, API_URL)) {
    return -1000;
  }

  apiHttp.addHeader("Content-Type", "application/json");
  apiHttp.addHeader("x-gate-key", GATE_KEY);
  const int status = apiHttp.POST(requestBody);
  if (status > 0) {
    responseBody = apiHttp.getString();
  }
  return status;
}

void sendScan(const String& code) {
  const String requestBody = "{\"code\":\"" + escapeJsonString(code) + "\"}";
  String responseBody;

  int status = postScanOnce(requestBody, responseBody);
  if (status < 0) {
    apiHttp.end();
    apiClient.stop();
    status = postScanOnce(requestBody, responseBody);
  }

  const bool accepted = (status == HTTP_CODE_OK &&
                         responseBody.indexOf("\"accepted\":true") >= 0);

  if (statsMutex != nullptr && xSemaphoreTake(statsMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    gStats.totalScans++;
    gStats.lastHttpStatus = status;
    if (status < 0) {
      gStats.totalDenied++;
      strncpy(gStats.lastDecision, "GAGAL KONEKSI", sizeof(gStats.lastDecision) - 1);
    } else if (accepted) {
      gStats.totalAccepted++;
      strncpy(gStats.lastDecision, "DITERIMA", sizeof(gStats.lastDecision) - 1);
    } else {
      gStats.totalDenied++;
      strncpy(gStats.lastDecision, "DITOLAK", sizeof(gStats.lastDecision) - 1);
    }
    xSemaphoreGive(statsMutex);
  }

  if (status < 0) {
    Serial.printf("Gate validation request failed: %s\n",
                  apiHttp.errorToString(status).c_str());
    apiHttp.end();
    apiClient.stop();
    denyGate();
    return;
  }

  Serial.printf("HTTP %d: %s\n", status, responseBody.c_str());
  if (accepted) {
    Serial.println(">>> OPEN GATE");
    openGate();
  } else {
    Serial.println(">>> DENIED");
    denyGate();
  }
}

// ==================== WEB SERVER HANDLERS (CORE 0) ====================
static esp_err_t indexHandler(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t captureHandler(httpd_req_t* req) {
  lastCaptureReqAt = millis();
  if (previewGray == nullptr || previewMutex == nullptr) {
    return httpd_resp_send_500(req);
  }

  // Tunggu sebentar jika preview belum pernah ditulis
  unsigned long waitStart = millis();
  while (!previewEverWritten && millis() - waitStart < 400) {
    vTaskDelay(pdMS_TO_TICKS(20));
  }

  uint8_t* jpgBuf = nullptr;
  size_t jpgLen = 0;
  bool encoded = false;

  if (xSemaphoreTake(previewMutex, pdMS_TO_TICKS(250)) == pdTRUE) {
    if (previewEverWritten && previewWidth > 0 && previewHeight > 0) {
      const size_t len = static_cast<size_t>(previewWidth) * static_cast<size_t>(previewHeight);
      encoded = fmt2jpg(previewGray, len, previewWidth, previewHeight,
                        PIXFORMAT_GRAYSCALE, streamJpegQuality, &jpgBuf, &jpgLen);
    }
    xSemaphoreGive(previewMutex);
  }

  if (!encoded || jpgBuf == nullptr) {
    if (jpgBuf != nullptr) free(jpgBuf);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Snapshot gagal");
    return ESP_FAIL;
  }

  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=gate-cam.jpg");
  const esp_err_t res = httpd_resp_send(req, reinterpret_cast<const char*>(jpgBuf), jpgLen);
  free(jpgBuf);
  return res;
}

static esp_err_t streamHandler(httpd_req_t* req) {
  if (previewGray == nullptr || streamGray == nullptr || previewMutex == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Preview buffer unavailable");
    return ESP_FAIL;
  }

  esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  if (res != ESP_OK) return res;
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");

  __atomic_add_fetch(&activeStreamClients, 1, __ATOMIC_SEQ_CST);
  char partBuf[64];
  unsigned long fpsStartedAt = millis();
  int sentFrames = 0;

  while (true) {
    int w = 0;
    int h = 0;
    // Hold the lock only for a quick copy, never during JPEG encoding
    if (xSemaphoreTake(previewMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      if (previewReady) {
        w = previewWidth;
        h = previewHeight;
        memcpy(streamGray, previewGray, static_cast<size_t>(w) * h);
        previewReady = false;
      }
      xSemaphoreGive(previewMutex);
    }
    if (w <= 0 || h <= 0) {
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }

    uint8_t* jpgBuf = nullptr;
    size_t jpgLen = 0;
    if (!fmt2jpg(streamGray, static_cast<size_t>(w) * h, w, h, PIXFORMAT_GRAYSCALE,
                 streamJpegQuality, &jpgBuf, &jpgLen)) {
      if (jpgBuf != nullptr) free(jpgBuf);
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }

    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    if (res == ESP_OK) {
      const int hlen = snprintf(partBuf, sizeof(partBuf), STREAM_PART,
                                static_cast<unsigned int>(jpgLen));
      res = httpd_resp_send_chunk(req, partBuf, hlen);
    }
    if (res == ESP_OK) {
      res = httpd_resp_send_chunk(req, reinterpret_cast<const char*>(jpgBuf), jpgLen);
    }
    free(jpgBuf);

    if (res != ESP_OK) {
      break;
    }

    sentFrames++;
    const unsigned long elapsed = millis() - fpsStartedAt;
    if (elapsed >= 2000) {
      streamFps = sentFrames * 1000.0f / elapsed;
      Serial.printf("Video: %.1f fps (%u bytes/frame)\n", streamFps, static_cast<unsigned>(jpgLen));
      sentFrames = 0;
      fpsStartedAt = millis();
    }
    vTaskDelay(1);
  }
  streamFps = 0.0f;

  __atomic_sub_fetch(&activeStreamClients, 1, __ATOMIC_SEQ_CST);
  return res;
}

static esp_err_t statusHandler(httpd_req_t* req) {
  MonitorStats snap;
  if (statsMutex != nullptr && xSemaphoreTake(statsMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
    snap = gStats;
    xSemaphoreGive(statsMutex);
  }

  bool isOpen = false;
  portENTER_CRITICAL(&gateMux);
  isOpen = gateIsOpen;
  portEXIT_CRITICAL(&gateMux);

  const long qrAgeSec = snap.hasLastQr
                            ? static_cast<long>((millis() - snap.lastQrAtMs) / 1000)
                            : -1;
  const int clients = __atomic_load_n(&activeStreamClients, __ATOMIC_SEQ_CST);

  String json;
  json.reserve(512);
  json += "{";
  json += "\"fps\":" + String(snap.fps, 1);
  json += ",\"streamFps\":" + String(static_cast<float>(streamFps), 1);
  json += ",\"frameW\":" + String(snap.frameW);
  json += ",\"frameH\":" + String(snap.frameH);
  json += ",\"previewW\":" + String(snap.previewW);
  json += ",\"previewH\":" + String(snap.previewH);
  json += ",\"aeLevel\":" + String(snap.aeLevel);
  json += ",\"aeAuto\":" + String(snap.aeAuto ? "true" : "false");
  json += ",\"vflip\":" + String(snap.vflip);
  json += ",\"hmirror\":" + String(snap.hmirror);
  json += ",\"overlay\":" + String(showOverlay ? "true" : "false");
  json += ",\"quality\":" + String(streamJpegQuality);
  json += ",\"trackActive\":" + String(snap.trackActive ? "true" : "false");
  json += ",\"trackSpan\":" + String(snap.trackSpan);
  json += ",\"focus\":" + String(snap.focusScore, 1);
  json += ",\"pxPerModule\":" + String(snap.pxPerModule, 1);
  json += ",\"gateOpen\":" + String(isOpen ? "true" : "false");
  json += ",\"clients\":" + String(clients);
  json += ",\"rssi\":" + String(WiFi.RSSI());
  json += ",\"uptimeSec\":" + String(millis() / 1000);
  json += ",\"freeHeap\":" + String(ESP.getFreeHeap());
  json += ",\"freePsram\":" + String(psramFound() ? ESP.getFreePsram() : 0);
  json += ",\"totalScans\":" + String(snap.totalScans);
  json += ",\"totalAccepted\":" + String(snap.totalAccepted);
  json += ",\"totalDenied\":" + String(snap.totalDenied);
  json += ",\"lastHttpStatus\":" + String(snap.lastHttpStatus);
  json += ",\"lastDecision\":\"" + escapeJsonString(String(snap.lastDecision)) + "\"";
  json += ",\"lastQr\":\"" + escapeJsonString(String(snap.lastQrText)) + "\"";
  json += ",\"lastQrAgeSec\":" + String(qrAgeSec);
  json += ",\"lastError\":\"" + escapeJsonString(String(snap.lastErrorText)) + "\"";
  json += "}";

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, json.c_str(), json.length());
}

static esp_err_t actionHandler(httpd_req_t* req) {
  char query[128] = "";
  char cmd[32] = "";
  char val[32] = "";

  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    httpd_query_key_value(query, "cmd", cmd, sizeof(cmd));
    httpd_query_key_value(query, "val", val, sizeof(val));
  }

  if (strcmp(cmd, "open") == 0) {
    pendingManualOpen = true;
  } else if (strcmp(cmd, "beep") == 0) {
    pendingBeep = true;
  } else if (strcmp(cmd, "reset") == 0) {
    pendingResetTracker = true;
  } else if (strcmp(cmd, "overlay") == 0) {
    showOverlay = (atoi(val) != 0);
  } else if (strcmp(cmd, "ae") == 0) {
    if (strcmp(val, "auto") == 0) {
      pendingAeAutoVal = true;
    } else {
      pendingAeAutoVal = false;
      pendingAeLevelVal = atoi(val);
    }
    pendingApplyAe = true;
  } else if (strcmp(cmd, "vflip") == 0) {
    pendingVflipVal = (atoi(val) != 0) ? 1 : 0;
    pendingApplyVflip = true;
  } else if (strcmp(cmd, "hmirror") == 0) {
    pendingHmirrorVal = (atoi(val) != 0) ? 1 : 0;
    pendingApplyHmirror = true;
  } else if (strcmp(cmd, "quality") == 0) {
    streamJpegQuality = static_cast<uint8_t>(constrain(atoi(val), 40, 90));
  }

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

static void startWebServers() {
  httpd_config_t webCfg = HTTPD_DEFAULT_CONFIG();
  webCfg.server_port = WEB_PORT;
  webCfg.stack_size = 6144;
  webCfg.max_open_sockets = 5;
  webCfg.lru_purge_enable = true;
  webCfg.core_id = 0;

  httpd_uri_t indexUri = {};
  indexUri.uri = "/";
  indexUri.method = HTTP_GET;
  indexUri.handler = indexHandler;

  httpd_uri_t statusUri = {};
  statusUri.uri = "/status";
  statusUri.method = HTTP_GET;
  statusUri.handler = statusHandler;

  httpd_uri_t captureUri = {};
  captureUri.uri = "/capture";
  captureUri.method = HTTP_GET;
  captureUri.handler = captureHandler;

  httpd_uri_t actionUri = {};
  actionUri.uri = "/action";
  actionUri.method = HTTP_GET;
  actionUri.handler = actionHandler;

  if (httpd_start(&webServer, &webCfg) == ESP_OK) {
    httpd_register_uri_handler(webServer, &indexUri);
    httpd_register_uri_handler(webServer, &statusUri);
    httpd_register_uri_handler(webServer, &captureUri);
    httpd_register_uri_handler(webServer, &actionUri);
    Serial.printf("Web dashboard ready: http://%s/\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("Failed to start web dashboard server.");
  }

  // Server kedua khusus MJPEG stream (port 81 + ctrl_port berbeda agar tidak bentrok)
  httpd_config_t streamCfg = HTTPD_DEFAULT_CONFIG();
  streamCfg.server_port = STREAM_PORT;
  streamCfg.ctrl_port += 1;
  streamCfg.stack_size = 8192;
  streamCfg.max_open_sockets = 2;
  streamCfg.lru_purge_enable = true;
  streamCfg.core_id = 0;

  httpd_uri_t streamUri = {};
  streamUri.uri = "/stream";
  streamUri.method = HTTP_GET;
  streamUri.handler = streamHandler;

  if (httpd_start(&streamServer, &streamCfg) == ESP_OK) {
    httpd_register_uri_handler(streamServer, &streamUri);
    Serial.printf("MJPEG stream ready : http://%s:%u/stream\n",
                  WiFi.localIP().toString().c_str(), STREAM_PORT);
  } else {
    Serial.println("Failed to start MJPEG stream server.");
  }
}

// ==================== MAIN TASKS ====================
void captureTask(void*);
void scanTask(void*);
void scanOnce();

void setup() {
  Serial.begin(115200);
  delay(500);

  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, BUZZER_OFF);

  gateServo.setPeriodHertz(50);
  gateServo.attach(SERVO_PIN, 500, 2400);
  gateServo.write(GATE_CLOSED_ANGLE);

  previewMutex = xSemaphoreCreateMutex();
  statsMutex = xSemaphoreCreateMutex();

  if (!initializeCamera()) {
    Serial.println("Camera setup failed; gate remains closed.");
    while (true) {
      delay(1000);
    }
  }

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(300);
    Serial.print(".");
  }

  apiClient.setInsecure();  // Hanya untuk development; gunakan CA cert di produksi.

  if (MDNS.begin(MDNS_HOST)) {
    MDNS.addService("http", "tcp", WEB_PORT);
    Serial.printf("\nmDNS aktif: http://%s.local/\n", MDNS_HOST);
  } else {
    Serial.println("\nmDNS gagal dimulai; gunakan alamat IP.");
  }

  startWebServers();

  Serial.printf("WiFi connected. IP: %s\n", WiFi.localIP().toString().c_str());
  Serial.println("Ready. Point a QR code at the camera.");
  beep(80, 2);

  decodeQueue = xQueueCreate(1, sizeof(camera_fb_t*));
  xTaskCreatePinnedToCore(captureTask, "capture", 6 * 1024, nullptr, 2, nullptr, 1);
  xTaskCreatePinnedToCore(scanTask, "qrScan", 32 * 1024, nullptr, 1, nullptr, 1);
}

// Grabs frames continuously so video never waits for QR decoding or the HTTPS call.
void captureTask(void*) {
  for (;;) {
    camera_fb_t* fb = esp_camera_fb_get();
    if (fb == nullptr) {
      Serial.println("Camera capture failed.");
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }
    // Skip preview work while the stream has not taken the previous frame
    const int viewers = __atomic_load_n(&activeStreamClients, __ATOMIC_SEQ_CST);
    if (!(previewReady && viewers > 0)) {
      publishPreviewFrame(fb);
    }

    // Keep only the newest frame waiting, so the decoder never idles for one
    camera_fb_t* stale = nullptr;
    if (xQueueReceive(decodeQueue, &stale, 0) == pdTRUE) {
      esp_camera_fb_return(stale);
    }
    if (xQueueSend(decodeQueue, &fb, 0) != pdTRUE) {
      esp_camera_fb_return(fb);
    }
    vTaskDelay(1);
  }
}

void scanTask(void*) {
  for (;;) {
    scanOnce();
    delay(1);
  }
}

void scanOnce() {
  applyPendingControls();
  updateGate();
  updateAdaptiveExposure();

  camera_fb_t* frame = nullptr;
  if (xQueueReceive(decodeQueue, &frame, pdMS_TO_TICKS(100)) != pdTRUE) {
    return;
  }

  static unsigned long statsStartedAt = millis();
  static unsigned long statsFrames = 0;
  statsFrames++;
  if (millis() - statsStartedAt >= 2000) {
    const float currentFps = statsFrames * 1000.0f / (millis() - statsStartedAt);
    if (statsMutex != nullptr && xSemaphoreTake(statsMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
      gStats.fps = currentFps;
      xSemaphoreGive(statsMutex);
    }
    Serial.printf("Scanning: %.1f fps (ae=%d, track=%s, viewers=%d)\n",
                  currentFps, currentAeLevel,
                  tracker.active ? "LOCKED" : "SEARCH",
                  __atomic_load_n(&activeStreamClients, __ATOMIC_SEQ_CST));
    statsStartedAt = millis();
    statsFrames = 0;
  }

  String code;
  const bool decoded = readQrCode(frame, code);
  esp_camera_fb_return(frame);  // release before the slow HTTPS call
  if (decoded) {
    lastQrDetectedAt = millis();
    if (code != lastSubmittedCode) {
      lastSubmittedCode = code;
      beep(35);
      Serial.printf("QR decoded: %s\n", code.c_str());
      sendScan(code);
      lastQrDetectedAt = millis();
    }
  } else if (lastSubmittedCode.length() > 0 &&
             millis() - lastQrDetectedAt > QR_REARM_TIMEOUT_MS) {
    lastSubmittedCode = "";
  }
}

void loop() {
  updateGate();
  delay(200);
}