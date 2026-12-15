#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ESP32Servo.h>
#include <DeneyapKartQRCodeReader.h>

// Pin kamera OV3660 pada Freenove ESP32-S3 WROOM CAM.
CameraPins freenoveS3CameraPins() {
  CameraPins pins;
  pins.PWDN_GPIO_NUM = -1;
  pins.RESET_GPIO_NUM = -1;
  pins.XCLK_GPIO_NUM = 15;
  pins.SIOD_GPIO_NUM = 4;
  pins.SIOC_GPIO_NUM = 5;
  pins.Y9_GPIO_NUM = 16;
  pins.Y8_GPIO_NUM = 17;
  pins.Y7_GPIO_NUM = 18;
  pins.Y6_GPIO_NUM = 12;
  pins.Y5_GPIO_NUM = 10;
  pins.Y4_GPIO_NUM = 8;
  pins.Y3_GPIO_NUM = 9;
  pins.Y2_GPIO_NUM = 11;
  pins.VSYNC_GPIO_NUM = 6;
  pins.HREF_GPIO_NUM = 7;
  pins.PCLK_GPIO_NUM = 13;
  return pins;
}

DKQRCodeReader qrReader(freenoveS3CameraPins());

const char* WIFI_SSID = "YOUR_WIFI";
const char* WIFI_PASS = "YOUR_PASS";
const char* API_URL   = "https://<project-ref>.supabase.co/functions/v1/gate-scan";
const char* GATE_KEY  = "PASTE-YOUR-RAW-KEY-HERE";

// Definisi Pin
const int BUZZER_PIN = 3;  // GPIO3 adalah strapping pin pada ESP32-S3.
const int SERVO_PIN  = 14;

// Pengaturan Sudut Palang Servo
const int GATE_CLOSED_ANGLE = 0;
const int GATE_OPEN_ANGLE   = 90;
const unsigned long QR_REARM_TIMEOUT_MS = 2000;

// Modul buzzer 3-pin umumnya active-low (bunyi saat LOW).
// Tukar LOW dan HIGH di bawah jika buzzer berbunyi terus saat diam.
const int BUZZER_ON  = LOW;
const int BUZZER_OFF = HIGH;

Servo gateServo;
String lastSubmittedCode;
unsigned long lastQrDetectedAt = 0;

void beep(int durationMs, int count = 1) {
  for (int i = 0; i < count; i++) {
    digitalWrite(BUZZER_PIN, BUZZER_ON);
    delay(durationMs);
    digitalWrite(BUZZER_PIN, BUZZER_OFF);
    if (i < count - 1) delay(100);
  }
}

void openGate() {
  beep(150, 1); // 1x beep pendek tanda tiket valid
  gateServo.write(GATE_OPEN_ANGLE);
  delay(3000);  // Palang terbuka selama 3 detik
  gateServo.write(GATE_CLOSED_ANGLE);
}

void denyGate() {
  beep(200, 3); // 3x beep tanda tiket ditolak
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

void setup() {
  Serial.begin(115200);

  // Inisialisasi Buzzer
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, BUZZER_OFF);

  // Inisialisasi servo pada GPIO 14
  gateServo.setPeriodHertz(50);
  gateServo.attach(SERVO_PIN, 500, 2400);
  gateServo.write(GATE_CLOSED_ANGLE);

  // Pastikan kamera dan PSRAM siap sebelum menerima QR.
  QRCodeReaderSetupErr cameraStatus = qrReader.setup();
  if (cameraStatus != SETUP_OK) {
    Serial.printf("QR camera setup failed (%d); gate remains closed.\n", cameraStatus);
    while (true) {
      delay(1000);
    }
  }
  qrReader.beginOnCore(0);

  // Koneksi WiFi
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nReady. Arahkan QR ke kamera Freenove ESP32-S3.");
  beep(80, 2); // 2x beep singkat tanda ESP32 siap
}

void sendScan(String code) {
  WiFiClientSecure client;
  client.setInsecure();              // dev only; pin the CA cert for production
  HTTPClient http;
  http.begin(client, API_URL);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-gate-key", GATE_KEY);

  String bodyJson = "{\"code\":\"" + escapeJsonString(code) + "\"}";
  int status = http.POST(bodyJson);
  String body = http.getString();
  Serial.printf("HTTP %d: %s\n", status, body.c_str());

  if (status == 200 && body.indexOf("\"accepted\":true") >= 0) {
    Serial.println(">>> OPEN GATE");
    openGate();
  } else {
    Serial.println(">>> DENIED");
    denyGate();
  }
  http.end();
}

void loop() {
  QRCodeData qrCodeData;
  if (qrReader.receiveQrCode(&qrCodeData, 100)) {
    if (!qrCodeData.valid) {
      Serial.println("QR tidak valid atau tidak dapat dibaca.");
      return;
    }

    String code = String(reinterpret_cast<const char*>(qrCodeData.payload));
    code.trim();
    if (code.length() == 0) {
      Serial.println("QR kosong, scan diabaikan.");
      return;
    }

    lastQrDetectedAt = millis();
    if (code != lastSubmittedCode) {
      lastSubmittedCode = code;
      Serial.printf("QR terbaca: %s\n", code.c_str());
      sendScan(code);
      lastQrDetectedAt = millis();
    }
  } else if (lastSubmittedCode.length() > 0 &&
             millis() - lastQrDetectedAt > QR_REARM_TIMEOUT_MS) {
    // QR yang sama bisa dipindai kembali setelah tidak terlihat beberapa saat.
    lastSubmittedCode = "";
  }
}