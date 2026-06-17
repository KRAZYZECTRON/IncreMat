#include <HardwareSerial.h>
#include "esp_log.h"
#include <DFRobotDFPlayerMini.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <PN532_I2C.h>
#include <PN532.h>
#include <Preferences.h>

#define ANALOG_PIN A10
#define ANALOG_PRESS_THRESHOLD 2000
#define ANALOG_RELEASE_THRESHOLD 1500

// Vibration motor (PWM via LEDC) on A9
#define VIBRATION_PIN        A9
#define VIBRATION_CHANNEL    4
#define VIBRATION_FREQ       20000   // 20 kHz — inaudible to avoid motor whine
#define VIBRATION_RES_BITS   8       // 0-255 duty
#define VIBRATION_DUTY       255     // 100% strength when pressed
#define VIBRATION_DURATION_MS 250   // pulse length per press

// PN532 NFC reader — I2C mode, shares the OLED I2C bus (SDA=GPIO5, SCL=GPIO6)
#define NFC_DEBUG              1       // 1 = print a 1s liveness heartbeat to serial; set 0 to silence
#define NFC_DEBUG_INTERVAL_MS  1000    // how often the heartbeat prints
#define NFC_POLL_TIMEOUT_MS    50      // per-loop card poll; keep small to not stall reps
#define NFC_ACTIVATION_RETRIES 0x05    // empty polls return fast; a present card still hits on try 1
#define NFC_RESCAN_COOLDOWN_MS 3000    // ignore the same card re-read within this window
#define NFC_SESSION_TIMEOUT_MS 30000   // finalize an offline session after this idle gap
#define NFC_UID_MAXLEN         7
#define NFC_MAX_KNOWN          32       // cached registered-user UIDs
#define NFC_MAX_BUFFERED       32       // offline sessions held until next sync
#define REPS_PER_LAYER 5
#define MAX_LAYERS 5
#define TOTAL_CHUNKS 20

#define OLED_SDA 5
#define OLED_SCL 6
#define OLED_WIDTH 128
#define OLED_HEIGHT 64
#define OLED_ADDR 0x3C
#define I2C_CLOCK_HZ 100000
#define I2C_TIMEOUT_MS 50
#define PN532_I2C_ADDR 0x24

// IncreMat BLE spec
#define BLE_DEVICE_NAME      "IncreMat"
#define BLE_SERVICE_UUID     "4fafc201-1fb5-459e-8fcc-c5c9c3319100"
#define BLE_CHAR_REP_COUNT   "4fafc201-1fb5-459e-8fcc-c5c9c3319101"
#define BLE_CHAR_REP_SPEED   "4fafc201-1fb5-459e-8fcc-c5c9c3319102"
#define BLE_CHAR_BATTERY     "4fafc201-1fb5-459e-8fcc-c5c9c3319103"
#define BLE_CHAR_MAT_PLACED  "4fafc201-1fb5-459e-8fcc-c5c9c3319104"
#define BLE_CHAR_MUSIC_TRACK "4fafc201-1fb5-459e-8fcc-c5c9c3319105"
#define BLE_CHAR_PLAYBACK    "4fafc201-1fb5-459e-8fcc-c5c9c3319106"
#define BLE_CHAR_NFC_SCAN    "4fafc201-1fb5-459e-8fcc-c5c9c3319107" // notify: UID tapped
#define BLE_CHAR_NFC_ROSTER  "4fafc201-1fb5-459e-8fcc-c5c9c3319108" // write: app pushes known UIDs
#define BLE_CHAR_NFC_OFFLINE "4fafc201-1fb5-459e-8fcc-c5c9c3319109" // notify+write: dump/ack offline log

HardwareSerial dfSerial(2);
DFRobotDFPlayerMini dfPlayer;
Adafruit_SSD1306 display(OLED_WIDTH, OLED_HEIGHT, &Wire, -1);

BLEServer* bleServer = nullptr;
BLECharacteristic* repCountChar  = nullptr;
BLECharacteristic* repSpeedChar  = nullptr;
BLECharacteristic* batteryChar   = nullptr;
BLECharacteristic* matPlacedChar = nullptr;
BLECharacteristic* musicChar     = nullptr;
BLECharacteristic* playbackChar  = nullptr;

// Multiple centrals can connect at once (e.g. the phone app AND the laptop HTML).
// Bluedroid's default build allows up to 3 concurrent links; we keep advertising
// until that many are joined. bleConnected is just "at least one client".
#define MAX_BLE_CLIENTS 3
int  bleClientCount = 0;
bool bleConnected = false;

uint16_t repCount = 0;
int currentLayer = 1;
int currentChunk = 1;
unsigned long firstRepMs = 0;
unsigned long lastRepMs = 0;
const unsigned long INACTIVITY_TIMEOUT_MS = 3UL * 60 * 1000;
bool wasPressed = false;
bool vibrating = false;
unsigned long vibrationStartMs = 0;
bool dfReady = false;
bool playing = false;
bool displayReady = false;

// Show a brief "NFC detected" banner on the OLED until this time
unsigned long nfcBannerUntilMs = 0;
#define NFC_BANNER_MS 1500
void updateDisplay(); // defined below; called from pollNfc()

// --- NFC (PN532) + identity ---
// Seeed PN532 library: split into a transport (I2C) + protocol object.
// Reuses the OLED I2C bus (Wire, SDA=GPIO5/SCL=GPIO6); IRQ/RST aren't needed for I2C.
PN532_I2C pn532_i2c(Wire);
PN532 nfc(pn532_i2c);
Preferences nfcPrefs;
bool nfcReady = false;

BLECharacteristic* nfcScanChar    = nullptr;
BLECharacteristic* nfcRosterChar  = nullptr;
BLECharacteristic* nfcOfflineChar = nullptr;

// Roster cache: UIDs of registered users (names live in Firebase, pushed by the app)
uint8_t knownUids[NFC_MAX_KNOWN][NFC_UID_MAXLEN];
uint8_t knownUidLens[NFC_MAX_KNOWN];
uint8_t knownCount = 0;

// Offline sessions buffered in flash until the app reconnects and uploads them
struct OfflineSession {
  uint8_t  uid[NFC_UID_MAXLEN];
  uint8_t  uidLen;
  uint16_t reps;
  uint32_t durationMs;
};
OfflineSession buffered[NFC_MAX_BUFFERED];
uint8_t bufferedCount = 0;
// The user currently training while offline (index into knownUids), and their tally
int activeUserIdx = -1;
uint16_t activeReps = 0;
unsigned long activeFirstRepMs = 0;
unsigned long activeLastRepMs = 0;

// Debounce repeated reads of the same card sitting in the field
uint8_t lastScanUid[NFC_UID_MAXLEN];
uint8_t lastScanLen = 0;
unsigned long lastScanMs = 0;

static bool i2cDevicePresent(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

static void scanI2cBus() {
  Serial.println("I2C scan start");
  uint8_t found = 0;
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    uint8_t err = Wire.endTransmission();
    if (err == 0) {
      Serial.printf("  I2C device at 0x%02X\n", addr);
      found++;
    }
  }
  if (found == 0) {
    Serial.println("  No I2C devices found");
  }
  Serial.println("I2C scan done");
}

void notifyRepCount() {
  if (!repCountChar) return;
  uint8_t buf[2];
  buf[0] = repCount & 0xFF;
  buf[1] = (repCount >> 8) & 0xFF;
  repCountChar->setValue(buf, 2);
  if (bleConnected) repCountChar->notify();
}

void notifyRepSpeed() {
  if (!repSpeedChar) return;
  float avgSeconds = 0.0f;
  if (repCount > 1 && firstRepMs != 0) {
    avgSeconds = (millis() - firstRepMs) / 1000.0f / (repCount - 1);
  }
  uint8_t buf[4];
  memcpy(buf, &avgSeconds, 4); // ESP32 is little-endian — matches spec
  repSpeedChar->setValue(buf, 4);
  if (bleConnected) repSpeedChar->notify();
}

void notifyBattery(uint8_t pct) {
  if (!batteryChar) return;
  batteryChar->setValue(&pct, 1);
  if (bleConnected) batteryChar->notify();
}

void notifyMatPlaced(uint8_t placed) {
  if (!matPlacedChar) return;
  matPlacedChar->setValue(&placed, 1);
  if (bleConnected) matPlacedChar->notify();
}

void notifyPlayback(uint8_t layer, uint8_t chunk) {
  if (!playbackChar) return;
  uint8_t buf[2] = { layer, chunk };
  playbackChar->setValue(buf, 2);
  if (bleConnected) playbackChar->notify();
}

void resetSession() {
  repCount = 0;
  currentLayer = 1;
  currentChunk = 1;
  firstRepMs = 0;
  playing = false;
  if (dfReady) dfPlayer.stop();
  Serial.println("Session reset");
}

// ---------------- NFC identity + offline buffering ----------------

void loadNfcStore() {
  nfcPrefs.begin("nfc", true);
  knownCount = nfcPrefs.getUChar("kcount", 0);
  if (knownCount > NFC_MAX_KNOWN) knownCount = NFC_MAX_KNOWN;
  if (knownCount) {
    nfcPrefs.getBytes("kuids", knownUids, (size_t)NFC_UID_MAXLEN * knownCount);
    nfcPrefs.getBytes("klens", knownUidLens, (size_t)knownCount);
  }
  bufferedCount = nfcPrefs.getUChar("bcount", 0);
  if (bufferedCount > NFC_MAX_BUFFERED) bufferedCount = NFC_MAX_BUFFERED;
  if (bufferedCount) {
    nfcPrefs.getBytes("bufs", buffered, sizeof(OfflineSession) * bufferedCount);
  }
  nfcPrefs.end();
  Serial.printf("NFC store: %u known UID(s), %u buffered session(s)\n",
                knownCount, bufferedCount);
}

void saveRoster() {
  nfcPrefs.begin("nfc", false);
  nfcPrefs.putUChar("kcount", knownCount);
  if (knownCount) {
    nfcPrefs.putBytes("kuids", knownUids, (size_t)NFC_UID_MAXLEN * knownCount);
    nfcPrefs.putBytes("klens", knownUidLens, (size_t)knownCount);
  }
  nfcPrefs.end();
}

void saveBuffer() {
  nfcPrefs.begin("nfc", false);
  nfcPrefs.putUChar("bcount", bufferedCount);
  if (bufferedCount) {
    nfcPrefs.putBytes("bufs", buffered, sizeof(OfflineSession) * bufferedCount);
  }
  nfcPrefs.end();
}

int findKnown(const uint8_t* uid, uint8_t len) {
  for (uint8_t i = 0; i < knownCount; i++) {
    if (knownUidLens[i] == len && memcmp(knownUids[i], uid, len) == 0) return i;
  }
  return -1;
}

void addKnown(const uint8_t* uid, uint8_t len) {
  if (len == 0 || len > NFC_UID_MAXLEN) return;
  if (findKnown(uid, len) >= 0) return;            // already cached
  if (knownCount >= NFC_MAX_KNOWN) {
    Serial.println("NFC roster full — cannot cache UID");
    return;
  }
  memcpy(knownUids[knownCount], uid, len);
  knownUidLens[knownCount] = len;
  knownCount++;
  saveRoster();
  Serial.println("NFC: cached a new known UID from app");
}

void notifyNfcScan(const uint8_t* uid, uint8_t len) {
  if (!nfcScanChar) return;
  uint8_t buf[1 + NFC_UID_MAXLEN];
  buf[0] = len;
  memcpy(buf + 1, uid, len);
  nfcScanChar->setValue(buf, 1 + len);
  if (bleConnected) nfcScanChar->notify();
}
// Close out the in-progress offline session and persist it for later upload
void finalizeOfflineSession() {
  if (activeUserIdx < 0) return;
  if (activeReps > 0 && bufferedCount < NFC_MAX_BUFFERED) {
    OfflineSession& s = buffered[bufferedCount];
    uint8_t len = knownUidLens[activeUserIdx];
    memcpy(s.uid, knownUids[activeUserIdx], len);
    s.uidLen = len;
    s.reps = activeReps;
    s.durationMs = (activeLastRepMs > activeFirstRepMs)
                     ? (uint32_t)(activeLastRepMs - activeFirstRepMs) : 0;
    bufferedCount++;
    saveBuffer();
    Serial.printf("NFC: buffered offline session (%u reps)\n", activeReps);
  } else if (activeReps > 0) {
    Serial.println("NFC: offline buffer full — session dropped");
  }
  activeUserIdx = -1;
  activeReps = 0;
}

// Stream all buffered sessions to the app (it uploads to Firebase, then acks)
void dumpOfflineSessions() {
  if (!nfcOfflineChar) return;
  for (uint8_t i = 0; i < bufferedCount; i++) {
    OfflineSession& s = buffered[i];
    uint8_t buf[1 + NFC_UID_MAXLEN + 2 + 4];
    uint8_t n = 0;
    buf[n++] = s.uidLen;
    memcpy(buf + n, s.uid, s.uidLen); n += s.uidLen;
    buf[n++] = s.reps & 0xFF;
    buf[n++] = (s.reps >> 8) & 0xFF;
    memcpy(buf + n, &s.durationMs, 4); n += 4; // little-endian, matches BLE spec
    nfcOfflineChar->setValue(buf, n);
    nfcOfflineChar->notify();
    delay(20); // small gap so back-to-back notifications aren't dropped
  }
  Serial.printf("NFC: dumped %u offline session(s) to app\n", bufferedCount);
}

void clearOfflineBuffer() {
  bufferedCount = 0;
  saveBuffer();
  Serial.println("NFC: offline buffer cleared after sync ack");
}

void pollNfc() {
#if NFC_DEBUG
  // Lightweight liveness heartbeat: probe I2C address only, avoiding extra PN532
  // command traffic while normal polling is active on the shared OLED/NFC bus.
  static unsigned long lastHeartbeatMs = 0;
  if (millis() - lastHeartbeatMs >= NFC_DEBUG_INTERVAL_MS) {
    lastHeartbeatMs = millis();
    Serial.println(i2cDevicePresent(PN532_I2C_ADDR)
      ? "[NFC] PN532 I2C alive — waiting for tag"
      : "[NFC] PN532 missing on I2C (check wiring / mode switch)");
  }
#endif
  if (!nfcReady) return;
  uint8_t uid[NFC_UID_MAXLEN];
  uint8_t uidLen = 0;
  if (!nfc.readPassiveTargetID(PN532_MIFARE_ISO14443A, uid, &uidLen,
                               NFC_POLL_TIMEOUT_MS)) return;
  if (uidLen == 0 || uidLen > NFC_UID_MAXLEN) return;

  // Debounce: same card still in the field
  if (uidLen == lastScanLen && memcmp(uid, lastScanUid, uidLen) == 0 &&
      (millis() - lastScanMs) < NFC_RESCAN_COOLDOWN_MS) {
    lastScanMs = millis();
    return;
  }
  memcpy(lastScanUid, uid, uidLen);
  lastScanLen = uidLen;
  lastScanMs = millis();

  // Acknowledge every genuine tap on serial + OLED, online or offline
  Serial.println("NFC detected");
  nfcBannerUntilMs = millis() + NFC_BANNER_MS;
  updateDisplay();

  Serial.print("NFC tap:");
  for (uint8_t i = 0; i < uidLen; i++) Serial.printf(" %02X", uid[i]);
  Serial.println();

  if (bleConnected) {
    // Online: app owns identity — hand it the UID for the Firebase lookup/registration
    notifyNfcScan(uid, uidLen);
  } else {
    // Offline: only cached (registered) users can be logged locally
    int idx = findKnown(uid, uidLen);
    if (idx >= 0) {
      finalizeOfflineSession();            // close out any previous trainer first
      activeUserIdx = idx;
      activeReps = 0;
      activeFirstRepMs = 0;
      Serial.println("NFC: offline session started for cached user");
    } else {
      Serial.println("NFC: unknown card offline — registration needs the app");
    }
  }
}

class BleServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer*) override {
    bleClientCount++;
    bleConnected = true;
    Serial.printf("BLE connected (%d client%s)\n",
                  bleClientCount, bleClientCount == 1 ? "" : "s");
    finalizeOfflineSession(); // bank any in-progress offline session so the app can pull it
    // Prime the freshly-joined client; notify() fans out to every subscriber, so
    // existing clients just harmlessly re-render the same values.
    notifyRepCount();
    notifyRepSpeed();
    notifyBattery(100);
    notifyMatPlaced(0x01);
    notifyPlayback((uint8_t)currentLayer, (uint8_t)currentChunk);
    // Keep advertising so additional centrals (phone + laptop) can still find us.
    if (bleClientCount < MAX_BLE_CLIENTS) {
      BLEDevice::startAdvertising();
    }
  }
  void onDisconnect(BLEServer*) override {
    if (bleClientCount > 0) bleClientCount--;
    bleConnected = (bleClientCount > 0);
    Serial.printf("BLE disconnected (%d client%s remaining) — re-advertising\n",
                  bleClientCount, bleClientCount == 1 ? "" : "s");
    // Always re-open the freed slot.
    BLEDevice::startAdvertising();
    // Only tear down the session once the LAST client leaves, so one device
    // dropping doesn't wipe the rep count the other device is still watching.
    if (bleClientCount == 0) {
      resetSession();
    }
  }
};

class MusicTrackCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    String v = c->getValue();
    Serial.printf("Music track received: \"%s\"\n", v.c_str());
  }
};
// App pushes the registered-user roster down to the cache.
//   [0x01][uidLen][uid...] = add a known UID    [0x02] = clear roster
class NfcRosterCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    String v = c->getValue();
    if (v.length() == 0) return;
    uint8_t cmd = (uint8_t)v[0];
    if (cmd == 0x01 && v.length() >= 2) {
      uint8_t len = (uint8_t)v[1];
      if (len <= NFC_UID_MAXLEN && v.length() >= (unsigned int)(2 + len)) {
        addKnown((const uint8_t*)v.c_str() + 2, len);
      }
    } else if (cmd == 0x02) {
      knownCount = 0;
      saveRoster();
      Serial.println("NFC: roster cleared by app");
    }
  }
};

// Offline-log sync handshake.
//   app writes [0x20] = send buffered sessions   [0x10] = ack upload, clear buffer
class NfcOfflineCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    String v = c->getValue();
    if (v.length() == 0) return;
    uint8_t cmd = (uint8_t)v[0];
    if (cmd == 0x20)      dumpOfflineSessions();
    else if (cmd == 0x10) clearOfflineBuffer();
  }
};

void updateDisplay() {
  if (!displayReady) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("IncreMat");
  display.setCursor(104, 0);
  display.print(bleConnected ? "BT*" : "BT-");
  display.drawLine(0, 10, 127, 10, SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(0, 16);
  display.println("Reps:");
  display.setTextSize(3);
  display.setCursor(0, 28);
  display.println(repCount);

  display.setTextSize(1);
  display.setCursor(0, 56);
  if (millis() < nfcBannerUntilMs) {
    // Highlighted banner across the bottom row so a tap is unmistakable
    display.fillRect(0, 54, 128, 10, SSD1306_WHITE);
    display.setTextColor(SSD1306_BLACK);
    display.setCursor(18, 56);
    display.print("NFC DETECTED");
    display.setTextColor(SSD1306_WHITE);
  } else {
    display.printf("L:%d  Chunk:%d", currentLayer, currentChunk);
  }
  display.display();
}

void playCurrentChunk() {
  Serial.printf("Playing folder %d, file %d\n", currentLayer, currentChunk);
  if (dfReady) dfPlayer.playFolder(currentLayer, currentChunk);
  notifyPlayback((uint8_t)currentLayer, (uint8_t)currentChunk);
  playing = true;
}

void setupBle() {
  BLEDevice::init(BLE_DEVICE_NAME);
  bleServer = BLEDevice::createServer();
  bleServer->setCallbacks(new BleServerCallbacks());

  BLEService* svc = bleServer->createService(BLE_SERVICE_UUID);

  repCountChar = svc->createCharacteristic(
    BLE_CHAR_REP_COUNT, BLECharacteristic::PROPERTY_NOTIFY);
  repCountChar->addDescriptor(new BLE2902());

  repSpeedChar = svc->createCharacteristic(
    BLE_CHAR_REP_SPEED, BLECharacteristic::PROPERTY_NOTIFY);
  repSpeedChar->addDescriptor(new BLE2902());

  batteryChar = svc->createCharacteristic(
    BLE_CHAR_BATTERY, BLECharacteristic::PROPERTY_NOTIFY);
  batteryChar->addDescriptor(new BLE2902());

  matPlacedChar = svc->createCharacteristic(
    BLE_CHAR_MAT_PLACED, BLECharacteristic::PROPERTY_NOTIFY);
  matPlacedChar->addDescriptor(new BLE2902());

  musicChar = svc->createCharacteristic(
    BLE_CHAR_MUSIC_TRACK, BLECharacteristic::PROPERTY_WRITE_NR);
  musicChar->setCallbacks(new MusicTrackCallbacks());

  playbackChar = svc->createCharacteristic(
    BLE_CHAR_PLAYBACK, BLECharacteristic::PROPERTY_NOTIFY);
  playbackChar->addDescriptor(new BLE2902());

  nfcScanChar = svc->createCharacteristic(
    BLE_CHAR_NFC_SCAN, BLECharacteristic::PROPERTY_NOTIFY);
  nfcScanChar->addDescriptor(new BLE2902());

  nfcRosterChar = svc->createCharacteristic(
    BLE_CHAR_NFC_ROSTER, BLECharacteristic::PROPERTY_WRITE);
  nfcRosterChar->setCallbacks(new NfcRosterCallbacks());

  nfcOfflineChar = svc->createCharacteristic(
    BLE_CHAR_NFC_OFFLINE,
    BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_WRITE);
  nfcOfflineChar->addDescriptor(new BLE2902());
  nfcOfflineChar->setCallbacks(new NfcOfflineCallbacks());

  svc->start();

  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(BLE_SERVICE_UUID);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
  Serial.printf("BLE advertising as \"%s\"\n", BLE_DEVICE_NAME);
}

void setup() {
  Serial.begin(115200);
  while (!Serial && millis() < 5000) delay(10);
  Serial.println("Starting...");
  
  Wire.begin(OLED_SDA, OLED_SCL);
  Wire.setClock(I2C_CLOCK_HZ);
  Wire.setTimeOut(I2C_TIMEOUT_MS);
  Serial.printf("I2C ready (SDA=%d SCL=%d @ %lu Hz)\n", OLED_SDA, OLED_SCL,
                (unsigned long)I2C_CLOCK_HZ);
  delay(5000);
  scanI2cBus();
  if (display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    displayReady = true;
    Serial.println("OLED ready");
    updateDisplay();
  } else {
    Serial.println("OLED failed - continuing without display");
  }

  esp_log_level_set("i2c.master", ESP_LOG_NONE);
  nfc.begin();
  if (nfc.getFirmwareVersion()) {
    nfc.SAMConfig();
    nfc.setPassiveActivationRetries(NFC_ACTIVATION_RETRIES);
    nfcReady = true;
    Serial.println("PN532 ready");
  } else {
    Serial.println("PN532 not found - continuing without NFC");
  }
  loadNfcStore();

  ledcAttach(VIBRATION_PIN, VIBRATION_FREQ, VIBRATION_RES_BITS);
  ledcWrite(VIBRATION_PIN, 0);
  Serial.println("Vibration motor ready");

  dfSerial.begin(9600, SERIAL_8N1, 44, 43);
  if (dfPlayer.begin(dfSerial)) {
    dfPlayer.volume(20);
    dfReady = true;
    Serial.println("DFPlayer ready");
  } else {
    Serial.println("DFPlayer failed - continuing without audio");
  }

  setupBle();
}

void loop() {
  // --- Let DFPlayer tell us when chunk is done ---
  if (playing && dfReady && dfPlayer.available()) {
    uint8_t type = dfPlayer.readType();
    if (type == DFPlayerPlayFinished) {
      Serial.println("Chunk finished");
      if (currentChunk < TOTAL_CHUNKS) {
        currentChunk++;
        playCurrentChunk();
      } else {
        playing = false;
        Serial.println("Session complete");
      }
      updateDisplay();
    }
  }

  // --- NFC: detect card taps (online -> app, offline -> local logging) ---
  pollNfc();

  // Clear the "NFC detected" banner once its window expires
  if (nfcBannerUntilMs != 0 && millis() >= nfcBannerUntilMs) {
    nfcBannerUntilMs = 0;
    updateDisplay();
  }

  // --- Analog rep detection (variable resistor + pulldown on A10) ---
  int val = analogRead(ANALOG_PIN);
  bool isPressed = wasPressed
      ? (val > ANALOG_RELEASE_THRESHOLD)
      : (val > ANALOG_PRESS_THRESHOLD);

  // --- Vibration motor: 1-second pulse when the mat is pressed ---
  if (!isPressed && wasPressed) {
    ledcWrite(VIBRATION_PIN, VIBRATION_DUTY);
    vibrating = true;
    vibrationStartMs = millis();
  }
  if (vibrating && (millis() - vibrationStartMs) >= VIBRATION_DURATION_MS) {
    ledcWrite(VIBRATION_PIN, 0);
    vibrating = false;
  }

  if (!isPressed && wasPressed) {
    repCount++;
    if (repCount == 1) firstRepMs = millis();
    lastRepMs = millis();
    Serial.printf("Rep count: %u\n", repCount);

    // Offline: attribute this rep to the cached user who tapped in
    if (!bleConnected && activeUserIdx >= 0) {
      if (activeReps == 0) activeFirstRepMs = millis();
      activeReps++;
      activeLastRepMs = millis();
    }

    // Start playing on first rep
    if (repCount == 1 && !playing) {
      playCurrentChunk();
    }

    // Every 5 reps, unlock next layer
    if (repCount % REPS_PER_LAYER == 0 && currentLayer < MAX_LAYERS) {
      currentLayer++;
      Serial.printf("Layer unlocked: %d\n", currentLayer);
      playCurrentChunk();
    }

    updateDisplay();
    notifyRepCount();
    notifyRepSpeed();
  }

  // --- Inactivity timeout: drop BLE after 3 min of no reps ---
  if (bleConnected && lastRepMs != 0 &&
      (millis() - lastRepMs) > INACTIVITY_TIMEOUT_MS) {
    Serial.println("Inactivity timeout — disconnecting all BLE clients");
    // disconnect() is async (the disconnect events fire later on the BLE task),
    // so iterating the live peer map here is safe.
    for (auto& peer : bleServer->getPeerDevices(false)) {
      bleServer->disconnect(peer.first);
    }
    lastRepMs = 0;
  }

  // --- Finalize an offline session that's gone idle ---
  if (activeUserIdx >= 0 && activeReps > 0 &&
      (millis() - activeLastRepMs) > NFC_SESSION_TIMEOUT_MS) {
    finalizeOfflineSession();
  }

  wasPressed = isPressed;
  delay(50);
}