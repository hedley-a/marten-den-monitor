#include <Arduino.h>
#include <Adafruit_SPIFlash.h>
#include <bluefruit.h>
#include <Wire.h>
#include <InternalFileSystem.h>
#include <Adafruit_LittleFS.h>

// v.1.0 revision 22:00 hrs Sunday 29th Nov 2026
// fresh-start-debug To snapshot conditions around BLE advertisment problem in field mode
// only transmits for once  - require ADV_BURST_MS 1500mS for reliable smartphone sync

////////////////
//#define DEBUG
//#define SNAPSHOT_TO_FLASH // Comment out for true zero-flash-write field current profiling

////////////////


// ============================================================================
// 1. TIMING & PIN DEFINITIONS (Seeed XIAO nRF52840)
// ============================================================================

#ifdef DEBUG
  #define LOOP_INTERVAL_MS        10000UL // 10-second loop cadence (debug)
  #define SLOW_SENSOR_INTERVAL_MS 30000UL // 30-second VBAT + SHT41 cadence (debug)
#else
  #define LOOP_INTERVAL_MS        60000UL // 60-second loop cadence (field)
  #define SLOW_SENSOR_INTERVAL_MS 600000UL // 10-minute VBAT + SHT41 cadence (field)
#endif

const char PASSCODE[] = "123456";
const uint8_t PASSCODE_LEN = 6;
#define MAX_ALLOWED_CLIENTS 2 
#define BLE_COOLDOWN 1   // times 60 second loop
const uint16_t ADV_WINDOW_SEC    = 20; 

#ifdef DEBUG
  const uint32_t AUTH_TIMEOUT_MS = 20000UL; // 20s for manual testing (nRF Connect)
#else
  const uint32_t AUTH_TIMEOUT_MS = 20000UL;  // 5s for production phone app
#endif

#define CONNECTED_INTERVAL_MS 5000UL // 5-second live update cadence when connected
#define ADV_BURST_MS          750UL  // 750ms beacon guarantees reliable phone discovery

// switch  - reeed or toggle to enable manual BLE connect and dump of data
// Jumper Pin: D3 on XIAO nRF52840 is physical pin P0.29
#define DUMP_PIN D3
#define DUMP_PORT_PIN 29 // P0.29

// Onboard Hardware Profiles
Adafruit_FlashTransport_QSPI flashTransport;

// SHT41 I2C Definitions
#define SHT41_ADDR 0x44  // Default I2C address for SHT41

// Dual NTC Thermistor & Half-Bias Reference Pins
const int PIN_EXCITATION = D9; // Switched 3V3 bias rail for NTC dividers
const int PIN_AMB = D0;        // A0 / D0: Ambient NTC Probe
const int PIN_DBP = D1;        // A1 / D1: DBP NTC Probe
const int PIN_HALF_BIAS = D2;  // A2 / D2 (P0.28): 18k/18k midpoint reference

enum LedColor {
  ALL_OFF = 0,
  RED_LED,
  GREEN_LED,
  BLUE_LED,
  YELLOW_LED,
  MAGENTA_LED,
  CYAN_LED,
  WHITE_LED
};

void setLed(LedColor colour);

// ============================================================================
// 2. THERMISTOR LOOKUP TABLE (-18°C to +60°C, 18k Bias)
// ============================================================================
const uint32_t R_BIAS = 18000;
const int16_t TEMP_OFFSET = 18;

const uint16_t R_TABLE[] = {
    61990, 59100, 56360, 53762, 51298, 48961, 46742,
    44636, // -18 to -11°C (0..7)
    42636, 40737, 38933, 37218, 35588, 34038, 32564,
    31161, // -10 to -3°C  (8..15)
    29827, 28557, 27348, 26196, 25099, 24054, 23058,
    22108, //  -2 to 5°C   (16..23)
    21203, 20339, 19516, 18730, 17979, 17263, 16579,
    15926, //   6 to 13°C  (24..31)
    15302, 14706, 14136, 13591, 13070, 12571, 12094,
    11638, //  14 to 21°C  (32..39)
    11202, 10784, 10383, 10000, 9633,  9281,  8944,
    8621, //  22 to 29°C  (40..47)
    8311,  8014,  7729,  7455,  7193,  6941,  6699,
    6467, //  30 to 37°C  (48..55)
    6245,  6030,  5825,  5627,  5437,  5255,  5079,
    4911, //  38 to 45°C  (56..63)
    4748,  4592,  4442,  4297,  4158,  4024,  3895,
    3771,                                          //  46 to 53°C  (64..71)
    3651,  3536,  3425,  3318,  3215,  3116,  3020 //  54 to 60°C  (72..78)
};
const int TABLE_SIZE = sizeof(R_TABLE) / sizeof(*R_TABLE);

// ============================================================================
// 3. OBJECTS, BLE & DERIVATIVE BUFFERS
// ============================================================================


BLEService loggerService = BLEService(0x1234);
BLECharacteristic dataChar    = BLECharacteristic(0x5678); // 24-byte sensor payload
BLECharacteristic authChar    = BLECharacteristic(0x5679); // Write 6-char passcode here
BLECharacteristic controlChar = BLECharacteristic(0x567A); // Write 1 to extend session +5 mins

volatile bool isAuthenticated = false;
volatile uint32_t sessionTimeoutMs = 30000UL; // 30s initial window (extends +5m on command)
volatile bool oneMinWarningSent = false;

// Control Characteristic Protocol Bytes (0x567A)
#define CTRL_CMD_EXTEND_5MIN   0x01 // App -> Logger: Extend session by 5 mins
#define CTRL_STATUS_WARN_1MIN  0x02 // Logger -> App: 1 minute left before disconnect


volatile bool isConnected = false;
volatile bool snapshotDelivered = false; 
volatile uint16_t activeConnHandle = BLE_CONN_HANDLE_INVALID;
volatile uint32_t connectTimestampMs = 0;
uint8_t bleSkipCycles = 0; 
bool bleInitialized = false;

volatile bool debugWoke = false;
bool dumpEnabled = false;
TaskHandle_t loopTaskHandle = NULL;
uint32_t nextWakeMs = 0;
uint32_t loopCounter = 0; // Added missing counter

// Joyce Study Central-Difference Buffers
float tHist[3] = {0.0f, 0.0f, 0.0f};   
float dbpHist[3] = {0.0f, 0.0f, 0.0f}; 
uint8_t dbpCount = 0;
float latestR_dev = 0.0f; 
bool rDevValid = false;

// 24-byte naturally aligned BLE payload (6 floats x 4 bytes = 24 bytes)
struct SensorPayload {
  float ambTemp;        // D0 Ambient NTC (°C)
  float dbpTemp;        // D1 DBP NTC (°C)
  float rDev;           // First derivative dT/dt (°C/min)
  float batteryVoltage; // VBAT (V)
  float sht41Temp;      // SHT41 Temp (°C, 0.1 res)
  float sht41Humid;     // SHT41 Humidity (%RH, 0.1 res)
};

SensorPayload payload = {0}; // Global payload persists across 30s BLE-only wakes

uint32_t lastSlowSampleMs = 0;
bool firstSlowSampleDone = false;

struct DailyStats {
  float minTemp, maxTemp;
  float minHumid, maxHumid;
  float minVbat, maxVbat;
};

DailyStats dailyStats = {999.0f, -999.0f, 999.0f, -999.0f, 999.0f, -999.0f};

// Control Characteristic Protocol Bytes (0x567A)
#define CTRL_CMD_EXTEND_5MIN   0x01 // App -> Logger: Extend session by 5 mins (1 byte)
#define CTRL_STATUS_WARN_1MIN  0x02 // Logger -> App: 1 minute left before disconnect (1 byte)
#define CTRL_CMD_SYNC_TIME     0x04 // App -> Logger: 0x04 + uint32_t local Unix epoch (5 bytes)

uint32_t baseEpochSec = 0; // 0 = unsynced (uses relative 24h rollover until synced)
uint32_t baseSyncMs   = 0;
uint32_t lastDayIndex = 0;
uint32_t dayStartMs   = 0;




void setLed(LedColor colour) {
  uint8_t r = HIGH, g = HIGH, b = HIGH; // Active-low: HIGH = OFF

  switch (colour) {
    case RED_LED:           r = LOW;  break;
    case GREEN_LED:         g = LOW;  break;
    case BLUE_LED:          b = LOW;  break;
    case YELLOW_LED:        r = LOW;  g = LOW;  break;
    case MAGENTA_LED:       r = LOW;  b = LOW;  break;
    case CYAN_LED:          g = LOW;  b = LOW;  break;
    case WHITE_LED:       r = LOW;  g = LOW;  b = LOW; break;
    case ALL_OFF:
    default:              break;
  }

  digitalWrite(LED_RED, r);
  digitalWrite(LED_GREEN, g);
  digitalWrite(LED_BLUE, b);
}

// DEBUG snapshot registers
struct RegSnapshot {
  uint32_t timestampMs;
  uint8_t  snapshotId;
  uint32_t loopCount;
  // Power, Reset & Peripheral registers
  uint32_t powerResetReas;
  uint32_t powerDcdc;
  uint32_t uart0Enable;
  uint32_t clockHfclkStat;
  uint32_t clockLfclkStat;
  // Radio & SoftDevice state
  uint32_t radioState;
  uint8_t  sdEnabled;
  bool     sdEvtPending;   // NVIC pending bit for SD_EVT_IRQn (SWI2_EGU2_IRQn)
  bool     advRunning;
  bool     advStartResult;
  uint8_t  skipCycles;
  // GPIO, Interrupts & FPU state
  uint32_t p0PinCnfDump;
  uint32_t gpioteIntenset;
  uint32_t nvicIspr0;      // Pending interrupts IRQ 0..31
  uint32_t fpuFpscr;
};

// DEBUG snapshot ring buffer
#define MAX_REG_SNAPSHOTS 24
RegSnapshot regBuffer[MAX_REG_SNAPSHOTS];
uint8_t regBufHead = 0;
uint8_t regBufCount = 0;
bool lastAdvOk = false; // Capture return value of Bluefruit.Advertising.start(0)


// Function Prototypes
void setLed(LedColor colour);
void readSHT41TempHumid(float &tempC, float &humidRH);
void shutdownOnboardFlash();
void setupBLE();
float lookupTempFloat(uint32_t resistance);
uint32_t readBurstAdc(int pin);
void measureNtcBurst(float &ambTempC, float &dbpTempC);
void resetDerivatives();
void updateDbpDerivative(float tempBurstAvgC, uint32_t sampleMs);
float readBatteryVoltage();
void armZeroPowerSenseWake();
void disarmZeroPowerSenseWake();
void enterDumpMode(bool onBoot);
void exitDumpMode();
void connect_callback(uint16_t conn_handle);
void secured_callback(uint16_t conn_handle);
void disconnect_callback(uint16_t conn_handle, uint8_t reason);
void data_read_authorize_cb(uint16_t conn_hdl, BLECharacteristic *chr, ble_gatts_evt_read_t *req);
uint8_t getBondedClientCount();
void clearFpuAndPowerDomains();
void printDebugReadings(uint32_t timestamp);
void handleDumpPinState();
void printDumpReadings(const SensorPayload &p, uint32_t sampleTimestampMs, bool didSlowSample);
void sampleFastSensors(SensorPayload &p, uint32_t sampleTimestampMs);
void sampleSlowSensors(SensorPayload &p);
void priorSensorSamplingDebug();
void postSensorSamplingDebug();
void bluetoothNotConnectedPriorDebug();
void bluetoothNotConnectedPostDebug();
void registerSnapshot(int snapshotId, uint32_t timestamp); //used to debug register states
void saveSnapshotsToFlash();
void loadSnapshotsFromFlash();
void setup();

// ============================================================================
// 4. ZERO-POWER GPIO SENSE (PORT EVENT) INTERRUPT HANDLER
// ============================================================================
extern "C" void GPIOTE_IRQHandler(void) {
  if (NRF_GPIOTE->EVENTS_PORT) {
    NRF_GPIOTE->EVENTS_PORT = 0;

    // Disable SENSE while pin is held LOW to prevent an interrupt storm
    NRF_P0->PIN_CNF[DUMP_PORT_PIN] &= ~GPIO_PIN_CNF_SENSE_Msk;
    debugWoke = true;

    // Immediately wake the main loop task from ulTaskNotifyTake()
    if (loopTaskHandle != NULL) {
      BaseType_t xHigherPriorityTaskWoken = pdFALSE;
      vTaskNotifyGiveFromISR(loopTaskHandle, &xHigherPriorityTaskWoken);
      portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
    }
  }
}

void armZeroPowerSenseWake() {
  pinMode(DUMP_PIN, INPUT_PULLUP);
  NRF_P0->PIN_CNF[DUMP_PORT_PIN] &= ~GPIO_PIN_CNF_SENSE_Msk;
  NRF_P0->PIN_CNF[DUMP_PORT_PIN] |= (GPIO_PIN_CNF_SENSE_Low << GPIO_PIN_CNF_SENSE_Pos);

  NRF_GPIOTE->EVENTS_PORT = 0;
  NRF_GPIOTE->INTENSET = GPIOTE_INTENSET_PORT_Msk;

  NVIC_SetPriority(GPIOTE_IRQn, 6);
  NVIC_ClearPendingIRQ(GPIOTE_IRQn);
  NVIC_EnableIRQ(GPIOTE_IRQn);
}


void disarmZeroPowerSenseWake() {
  NRF_GPIOTE->INTENCLR = GPIOTE_INTENCLR_PORT_Msk;
  NRF_P0->PIN_CNF[DUMP_PORT_PIN] &= ~GPIO_PIN_CNF_SENSE_Msk;
  NRF_GPIOTE->EVENTS_PORT = 0;
}

void enterDumpMode(bool onBoot) {
  disarmZeroPowerSenseWake();
  dumpEnabled = true;
  debugWoke = false;
  bleSkipCycles = 0;
  ulTaskNotifyTake(pdTRUE, 0);

  if (onBoot) {
    loadSnapshotsFromFlash(); // Recover snapshots saved before USB reset
  }

  NRF_UART0->ENABLE = UART_ENABLE_ENABLE_Enabled;
  Serial.begin(115200);

  pinMode(LED_GREEN, OUTPUT);
  for (int i = 0; i < 6; i++) {
    digitalWrite(LED_GREEN, LOW);
    delay(150);
    digitalWrite(LED_GREEN, HIGH);
    delay(150);
  }

  // Wait up to 10s for Serial Monitor to open so output isn't missed
  uint32_t waitStart = millis();
  while (!Serial && (millis() - waitStart < 10000)) {
    delay(50);
  }
  delay(200);

  if (onBoot) {
    Serial.println("DEBUG MODE ACTIVE (Boot): Send 'd' anytime to print register dump.");
  } else {
    Serial.println("DEBUG MODE ACTIVE (PORT SENSE Wake): Send 'd' anytime to print register dump.");
  }
  printDebugReadings(millis());
}


void exitDumpMode() {
  dumpEnabled = false;
  if (bleInitialized && Bluefruit.Advertising.isRunning()) {
    Bluefruit.Advertising.stop();
  }
  Serial.end();
  NRF_UART0->ENABLE = 0;
  armZeroPowerSenseWake();
}

// Requires 5 consecutive LOW readings over 50ms (10ms spacing) to confirm reed switch / link
bool isDebugSwitchClosed(bool useTicklessSleep) {
  for (int i = 0; i < 5; i++) {
    if (digitalRead(DUMP_PIN) != LOW) {
      return false; // Immediate bailout if HIGH (no wasted delay)
    }
    if (i < 4) {
      if (useTicklessSleep) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10)); // 0 uA CPU overhead in loop()
      } else {
        delay(10); // Safe before scheduler / sleep setup in setup()
      }
    }
  }
  return true;
}

void handleDumpPinState() {
  bool jumperGrounded = false;
  if (digitalRead(DUMP_PIN) == LOW || debugWoke) {
    jumperGrounded = isDebugSwitchClosed(true);
  }

  if (jumperGrounded && !dumpEnabled) {
    enterDumpMode(false);
    nextWakeMs = millis() + LOOP_INTERVAL_MS;
  } else if (!jumperGrounded && dumpEnabled) {
    exitDumpMode();
  } else if (!jumperGrounded && debugWoke) {
    // Stray EMI glitch or brief reed bounce: clear flag and re-arm zero-power sense
    debugWoke = false;
    armZeroPowerSenseWake();
  }
}

// ============================================================================
// 5. HARDWARE POWER OPTIMIZATION
// ============================================================================
void shutdownOnboardFlash() {
  flashTransport.begin();
  flashTransport.runCommand(0xB9);
  flashTransport.end();
}

void configureHardwarePins() {

  // Configure Debug reed switch / jumper pin with internal pull-up
  pinMode(DUMP_PIN, INPUT_PULLUP);

  // Keep external QSPI Flash #CS HIGH so it stays locked in 0xB9 Deep Power-Down (~1 uA)
  pinMode(PIN_QSPI_CS, OUTPUT);
  digitalWrite(PIN_QSPI_CS, HIGH);

  // Disable onboard battery voltage divider (P0.14: HIGH = OFF, LOW = ON)
  pinMode(VBAT_ENABLE, OUTPUT);
  digitalWrite(VBAT_ENABLE, HIGH);

  // Ensure thermistor excitation rail is OFF (0 uA leak)
  pinMode(PIN_EXCITATION, OUTPUT);
  digitalWrite(PIN_EXCITATION, LOW);

  // Set analog probe & half-bias inputs to high-impedance INPUT (no pull
  // resistors)
  pinMode(PIN_AMB, INPUT);
  pinMode(PIN_DBP, INPUT);
  pinMode(PIN_HALF_BIAS, INPUT);

  pinMode(LED_RED, OUTPUT);
  pinMode(LED_GREEN, OUTPUT);
  pinMode(LED_BLUE, OUTPUT);
  setLed(ALL_OFF);

  // Clamp unused P1 edge pins to Ground (Exclude P1.14 which is D9 /
  // PIN_EXCITATION)
  uint8_t p1_unused[] = {11, 12, 13, 15};
  for (uint8_t i = 0; i < sizeof(p1_unused); i++) {
    NRF_P1->PIN_CNF[p1_unused[i]] =
        (GPIO_PIN_CNF_DIR_Input << GPIO_PIN_CNF_DIR_Pos) |
        (GPIO_PIN_CNF_PULL_Pulldown << GPIO_PIN_CNF_PULL_Pos);
  }
}

// ============================================================================
// 6. BLUETOOTH SETUP AUTHENTICATION, TIMING AND SESSION CONTROL
// ============================================================================

char deviceName[20] = "Logger-0000";

void loadDeviceName() {
  // Default unique name from burnt-in 64-bit Nordic FICR Device ID
  uint16_t shortId = (uint16_t)(NRF_FICR->DEVICEID[0] & 0xFFFF);
  snprintf(deviceName, sizeof(deviceName), "Logger-%04X", shortId);

  // Override with admin-configured friendly name if saved in InternalFS
  InternalFS.begin();
  Adafruit_LittleFS_Namespace::File f = InternalFS.open("/name.txt", Adafruit_LittleFS_Namespace::FILE_O_READ);
  if (f) {
    size_t len = f.readBytes(deviceName, sizeof(deviceName) - 1);
    if (len > 0) {
      deviceName[len] = '\0';
    }
    f.close();
  }
}

uint8_t getBondedClientCount() {
  uint8_t count = 0;
  Adafruit_LittleFS_Namespace::File dir = InternalFS.open("/adafruit/bond_prph");
  if (dir && dir.isDirectory()) {
    while (Adafruit_LittleFS_Namespace::File entry = dir.openNextFile()) {
      if (!entry.isDirectory()) count++;
      entry.close();
    }
    dir.close();
  }
  return count;
}

bool isPeerBonded(uint16_t conn_handle) {
  BLEConnection* conn = Bluefruit.Connection(conn_handle);
  if (!conn) return false;
  ble_gap_addr_t peerAddr = conn->getPeerAddr();
  bond_keys_t bkeys;
  return bond_load_keys(BLE_GAP_ROLE_PERIPH, &peerAddr, &bkeys);
}

void connect_callback(uint16_t conn_handle) {
  // Enforce Allowlist in Field Mode once MAX_ALLOWED_CLIENTS are bonded
  if (!dumpEnabled && getBondedClientCount() >= MAX_ALLOWED_CLIENTS) {
    if (!isPeerBonded(conn_handle)) {
      Bluefruit.disconnect(conn_handle);
      return;
    }
  }

  isConnected = true;
  isAuthenticated = false;
  snapshotDelivered = false;
  oneMinWarningSent = false;
  activeConnHandle = conn_handle;
  connectTimestampMs = millis();
  sessionTimeoutMs = 30000UL; // 30 second initial window timeout
  if (loopTaskHandle != NULL) xTaskNotifyGive(loopTaskHandle);
}

void secured_callback(uint16_t conn_handle) {
  if (dumpEnabled) {
    Serial.println("BLE Link Encrypted & Bonded.");
  }
}

void disconnect_callback(uint16_t conn_handle, uint8_t reason) {
  (void)conn_handle;
  (void)reason;
  isConnected = false;
  isAuthenticated = false;
  activeConnHandle = BLE_CONN_HANDLE_INVALID;
}

// Authorize data read ONLY if passcode was verified
void data_read_authorize_cb(uint16_t conn_hdl, BLECharacteristic* chr, ble_gatts_evt_read_t* req) {
  (void)chr;
  (void)req;
  if (isAuthenticated || dumpEnabled) {
    snapshotDelivered = true;
    ble_gatts_rw_authorize_reply_params_t reply = { .type = BLE_GATTS_AUTHORIZE_TYPE_READ };
    reply.params.read.gatt_status = BLE_GATT_STATUS_SUCCESS;
    sd_ble_gatts_rw_authorize_reply(conn_hdl, &reply);
  } else {
    ble_gatts_rw_authorize_reply_params_t reply = { .type = BLE_GATTS_AUTHORIZE_TYPE_READ };
    reply.params.read.gatt_status = BLE_GATT_STATUS_ATTERR_READ_NOT_PERMITTED;
    sd_ble_gatts_rw_authorize_reply(conn_hdl, &reply);
  }
}

// Verify 6-character passcode written by phone app
void auth_write_cb(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len) {
  (void)chr;
  if (len == PASSCODE_LEN && memcmp(data, PASSCODE, PASSCODE_LEN) == 0) {
    isAuthenticated = true;
    // Automatically bond phone during Debug/Admin mode so it enters the allowlist
    if (dumpEnabled) {
      BLEConnection* conn = Bluefruit.Connection(conn_hdl);
      if (conn) conn->requestPairing();
    }
  } else {
    Bluefruit.disconnect(conn_hdl); // Immediate kick on wrong passcode
  }
}

// Extend session by 5 minutes when user taps prompt in phone app
void control_write_cb(uint16_t conn_hdl, BLECharacteristic* chr, uint8_t* data, uint16_t len) {
  (void)conn_hdl;
  (void)chr;
  if (!isAuthenticated || len < 1) return;

  if (data[0] == CTRL_CMD_EXTEND_5MIN) {
    sessionTimeoutMs += 300000UL; // Add 5 minutes
    oneMinWarningSent = false;    // Re-arm 1-minute warning
    if (dumpEnabled) {
      Serial.println("BLE Session extended by +5 minutes.");
    }
  } else if (data[0] == CTRL_CMD_SYNC_TIME && len >= 5) {
    uint32_t syncedEpoch;
    memcpy(&syncedEpoch, &data[1], sizeof(uint32_t)); // Little-endian uint32_t
    baseEpochSec = syncedEpoch;
    baseSyncMs   = millis();
    lastDayIndex = baseEpochSec / 86400UL;
    if (dumpEnabled) {
      Serial.print("Wall-clock synced to epoch: ");
      Serial.println(baseEpochSec);
    }
  }
}
void setupBLE() {
  if (dumpEnabled) { Serial.println("BLE 1: config..."); Serial.flush(); }

  Bluefruit.autoConnLed(false); // Keep blue LED off to save battery
  Bluefruit.configPrphBandwidth(BANDWIDTH_MAX);
  Bluefruit.configAttrTableSize(1024); // Ensure plenty of GATT table RAM for 3 chars + CCCDs

  if (dumpEnabled) { Serial.println("BLE 2: begin..."); Serial.flush(); }
  Bluefruit.begin();
  Bluefruit.setTxPower(0);
  loadDeviceName();
  Bluefruit.setName(deviceName); // default logger-XXXX OR friendlyName

  Bluefruit.Periph.setConnectCallback(connect_callback);
  Bluefruit.Periph.setDisconnectCallback(disconnect_callback);
  Bluefruit.Security.setSecuredCallback(secured_callback);

  if (dumpEnabled) { Serial.println("BLE 3: service..."); Serial.flush(); }
  loggerService.begin();

  if (dumpEnabled) { Serial.println("BLE 4: dataChar..."); Serial.flush(); }
  dataChar.setProperties(CHR_PROPS_READ | CHR_PROPS_NOTIFY);
  dataChar.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
  dataChar.setFixedLen(sizeof(SensorPayload));
  dataChar.setReadAuthorizeCallback(data_read_authorize_cb);
  dataChar.begin();

  if (dumpEnabled) { Serial.println("BLE 5: authChar & controlChar..."); Serial.flush(); }
  authChar.setProperties(CHR_PROPS_WRITE);
  authChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
  authChar.setFixedLen(PASSCODE_LEN);
  authChar.setWriteCallback(auth_write_cb);
  authChar.begin();

  controlChar.setProperties(CHR_PROPS_WRITE | CHR_PROPS_NOTIFY);
  controlChar.setPermission(SECMODE_OPEN, SECMODE_OPEN);
  controlChar.setMaxLen(20);  // Allows 1-byte commands and 5-byte time sync packet
  controlChar.setWriteCallback(control_write_cb);
  controlChar.begin();

  Bluefruit.Advertising.clearData();
  Bluefruit.ScanResponse.clearData();

  Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);
  Bluefruit.Advertising.addService(loggerService);
  Bluefruit.ScanResponse.addName();

  Bluefruit.Advertising.restartOnDisconnect(false);
  Bluefruit.Advertising.setInterval(32, 32); // Lock fast 20 ms interval (0.625 ms units)
  Bluefruit.Advertising.setFastTimeout(3);  // set > than 1.5 second burst window
  bleInitialized = true;
}



// ============================================================================
// 7. BURST NTC THERMISTOR FILTERING, R-DERIVATIVE & VBAT SENSING
// ============================================================================
// Implements a burst sampling of the dual NTC thermistors, calculates the first derivative of the DBP temperature, 
//and reads the battery voltage. 
// The code uses a lookup table for temperature conversion and handles the analog readings with appropriate delays and 
//averaging to ensure accurate measurements.
float lookupTempFloat(uint32_t resistance) {
  if (resistance < 500 || resistance > 100000)
    return -99.99f;
  if (resistance >= R_TABLE[0])
    return (float)(0 - TEMP_OFFSET);
  if (resistance <= R_TABLE[TABLE_SIZE - 1])
    return (float)((TABLE_SIZE - 1) - TEMP_OFFSET);
  int low = 0;
  int high = TABLE_SIZE - 1;
  while (low <= high) {
    int mid = low + (high - low) / 2;
    uint16_t tableVal = R_TABLE[mid];
    if (tableVal == resistance) {
      return (float)(mid - TEMP_OFFSET);
    } else if (tableVal > resistance) {
      low = mid + 1;
    } else {
      high = mid - 1;
    }
  }
  float r1 = (float)R_TABLE[high];
  float r2 = (float)R_TABLE[low];
  float t1 = (float)(high - TEMP_OFFSET);
  return t1 + ((r1 - (float)resistance) / (r1 - r2));
}
// 18-sample trimmed burst: 500us spacing cuts excitation on-time by 75% (~1 uA
// saved)
uint32_t readBurstAdc(int pin) {
  (void)analogRead(pin); // Dummy read to clear SAADC sample-and-hold capacitor
  delayMicroseconds(200);
  uint32_t sum = 0;
  uint32_t minVal = 65535;
  uint32_t maxVal = 0;
  for (int i = 0; i < 18; i++) {
    uint32_t val = analogRead(pin);
    if (val < minVal)
      minVal = val;
    if (val > maxVal)
      maxVal = val;
    sum += val;
    delayMicroseconds(500);
  }
  return (sum - minVal - maxVal) >> 4;
}
void measureNtcBurst(float &ambTempC, float &dbpTempC) {
  analogReference(AR_INTERNAL_3_0);
  analogReadResolution(12);
  digitalWrite(PIN_EXCITATION, HIGH);
  delay(3); // Settles 18k + 10nF (>21 tau)
  uint32_t vMid = readBurstAdc(PIN_HALF_BIAS);
  uint32_t vAmb = readBurstAdc(PIN_AMB);
  uint32_t vDbp = readBurstAdc(PIN_DBP);
  digitalWrite(PIN_EXCITATION, LOW);
  uint32_t vExcitation = 2 * vMid;
  uint32_t rAmb = (vExcitation > vAmb && vAmb > 10)
                      ? (R_BIAS * vAmb) / (vExcitation - vAmb)
                      : 0;
  uint32_t rDbp = (vExcitation > vDbp && vDbp > 10)
                      ? (R_BIAS * vDbp) / (vExcitation - vDbp)
                      : 0;
  if (dumpEnabled) {
    Serial.print("RAW ADC -> vMid: ");
    Serial.print(vMid);
    Serial.print(" | vAmb: ");
    Serial.print(vAmb);
    Serial.print(" (R=");
    Serial.print(rAmb);
    Serial.print(")");
    Serial.print(" | vDbp: ");
    Serial.print(vDbp);
    Serial.print(" (R=");
    Serial.print(rDbp);
    Serial.println(")");
  }
  ambTempC = lookupTempFloat(rAmb);
  dbpTempC = lookupTempFloat(rDbp);
}
void resetDerivatives() {
  dbpCount = 0;
  rDevValid = false;
  latestR_dev = 0.0f;
}
void updateDbpDerivative(float tempBurstAvgC, uint32_t sampleMs) {
  if (tempBurstAvgC <= -90.0f) {
    resetDerivatives();
    return;
  }
  float tNowMin = sampleMs / 60000.0f;
  if (dbpCount < 3) {
    tHist[dbpCount] = tNowMin;
    dbpHist[dbpCount] = tempBurstAvgC;
    dbpCount++;
    if (dbpCount < 3)
      return;
  } else {
    tHist[0] = tHist[1];
    tHist[1] = tHist[2];
    tHist[2] = tNowMin;
    dbpHist[0] = dbpHist[1];
    dbpHist[1] = dbpHist[2];
    dbpHist[2] = tempBurstAvgC;
  }
  float dtTemp = tHist[2] - tHist[0];
  if (dtTemp <= 0.05f)
    return;
  latestR_dev = (dbpHist[2] - dbpHist[0]) / dtTemp;
  rDevValid = true;
}
float readBatteryVoltage() {
  digitalWrite(VBAT_ENABLE, LOW);
  delay(5);
  analogReference(AR_INTERNAL_3_0);
  analogReadResolution(12);
  (void)analogRead(PIN_VBAT);
  delayMicroseconds(200);
  uint32_t adcSum = 0;
  for (int i = 0; i < 4; i++) {
    adcSum += analogRead(PIN_VBAT);
    delayMicroseconds(500);
  }
  float avgAdc = adcSum / 4.0f;
  digitalWrite(VBAT_ENABLE, HIGH);
  return (avgAdc / 4096.0f) * 3.6f * (1510.0f / 510.0f);
}



// ============================================================================
// 8. SENSOR SAMPLING
// ============================================================================

// Helper for Sensirion CRC-8 check (Polynomial 0x31, Init 0xFF)
uint8_t sht41Crc8(const uint8_t *data, size_t len) {
  uint8_t crc = 0xFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; b++) {
      crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : (crc << 1);
    }
  }
  return crc;
}

void readSHT41TempHumid(float &tempC, float &humidRH) {
  tempC = NAN;
  humidRH = NAN;

  NRF_TWIM0->ENABLE = (TWIM_ENABLE_ENABLE_Enabled << TWIM_ENABLE_ENABLE_Pos);
  Wire.beginTransmission(SHT41_ADDR);
  Wire.write(0xE0); // Low precision T (°C) & RH (1.6ms max)
  if (Wire.endTransmission() != 0) {
    NRF_TWIM0->ENABLE = 0;
    return;
  }

  delay(2);

  if (Wire.requestFrom((uint8_t)SHT41_ADDR, (uint8_t)6) == 6) {
    uint8_t buf[6];
    for (int i = 0; i < 6; i++) {
      buf[i] = Wire.read();
    }

    if (sht41Crc8(&buf[0], 2) == buf[2] && sht41Crc8(&buf[3], 2) == buf[5]) {
      uint16_t rawTemp = ((uint16_t)buf[0] << 8) | buf[1];
      uint16_t rawHum  = ((uint16_t)buf[3] << 8) | buf[4];

      float rawTempC = -45.0f + 175.0f * ((float)rawTemp / 65535.0f);
      float rawHumRH = -6.0f + 125.0f * ((float)rawHum / 65535.0f);

      tempC   = roundf(rawTempC * 10.0f) / 10.0f;
      humidRH = roundf(rawHumRH * 10.0f) / 10.0f;

      if (humidRH < 0.0f) humidRH = 0.0f;
      if (humidRH > 100.0f) humidRH = 100.0f;
    }
  }
  NRF_TWIM0->ENABLE = 0; // Shut down TWIM0 peripheral (0 uA in sleep)
}

void updateDailyStats(float tempC, float humidRH, float vbat) {
  if (!isnan(tempC)) {
    if (tempC < dailyStats.minTemp) dailyStats.minTemp = tempC;
    if (tempC > dailyStats.maxTemp) dailyStats.maxTemp = tempC;
  }
  if (!isnan(humidRH)) {
    if (humidRH < dailyStats.minHumid) dailyStats.minHumid = humidRH;
    if (humidRH > dailyStats.maxHumid) dailyStats.maxHumid = humidRH;
  }
  if (vbat > 0.5f) {
    if (vbat < dailyStats.minVbat) dailyStats.minVbat = vbat;
    if (vbat > dailyStats.maxVbat) dailyStats.maxVbat = vbat;
  }
}

void sampleFastSensors(SensorPayload &p, uint32_t sampleTimestampMs) {
  measureNtcBurst(p.ambTemp, p.dbpTemp);
  updateDbpDerivative(p.dbpTemp, sampleTimestampMs);
  p.rDev = rDevValid ? latestR_dev : NAN;
}


uint32_t getCurrentEpochSec() {
  if (baseEpochSec == 0) return 0; // Unsynced
  return baseEpochSec + ((uint32_t)(millis() - baseSyncMs) / 1000UL);
}

void resetDailyStats() {
  dailyStats = {999.0f, -999.0f, 999.0f, -999.0f, 999.0f, -999.0f};
}

void sampleSlowSensors(SensorPayload &p) {
  uint32_t nowEpoch = getCurrentEpochSec();
  if (nowEpoch > 0) {
    // Wall-clock synced: roll over at exact midnight (00:00:00)
    uint32_t currentDay = nowEpoch / 86400UL;
    if (currentDay != lastDayIndex) {
      resetDailyStats();
      lastDayIndex = currentDay;
    }
  } else {
    // Unsynced fallback: roll over every 24 hours from boot
    if ((uint32_t)(millis() - dayStartMs) >= 86400000UL) {
      resetDailyStats();
      dayStartMs += 86400000UL;
    }
  }

  p.batteryVoltage = readBatteryVoltage();
  readSHT41TempHumid(p.sht41Temp, p.sht41Humid);
  updateDailyStats(p.sht41Temp, p.sht41Humid, p.batteryVoltage);
}


// ============================================================================
// 9. DEBUG AND PRINTING
// ============================================================================

//1. Target,Blue,Yellow,Magenta,Cyan,White OR All Off 

void bluetoothNotConnectedPriorDebug() {
#ifdef DEBUG
  setLed(BLUE_LED);
#else
  //do nothing
#endif
}

void bluetoothNotConnectedPostDebug() {
#ifdef DEBUG
  // do something
#else
  //do nothing
#endif
  setLed(ALL_OFF);
}

void registerSnapshot(int snapshotId, uint32_t timestamp) {
#ifdef DEBUG
  RegSnapshot &s = regBuffer[regBufHead];
  s.timestampMs    = timestamp;
  s.snapshotId     = (uint8_t)snapshotId;
  s.loopCount      = loopCounter;

  // Safe peripheral & SoftDevice API reads (NEVER read NRF_RADIO/NRF_POWER/NRF_CLOCK directly!)
  uint32_t rstReas = 0;
  sd_power_reset_reason_get(&rstReas);
  s.powerResetReas = rstReas;
  s.powerDcdc      = 0;
  s.uart0Enable    = NRF_UART0->ENABLE;
  s.clockHfclkStat = 0;
  s.clockLfclkStat = 0;

  // Radio & SoftDevice (via SoftDevice API only)
  s.radioState     = 0;
  uint8_t sdEn     = 0;
  sd_softdevice_is_enabled(&sdEn);
  s.sdEnabled      = sdEn;
  s.sdEvtPending   = (NVIC_GetPendingIRQ(SD_EVT_IRQn) != 0);
  s.advRunning     = bleInitialized ? Bluefruit.Advertising.isRunning() : false;
  s.advStartResult = lastAdvOk;
  s.skipCycles     = bleSkipCycles;

  // GPIO, NVIC & FPU (application-owned)
  s.p0PinCnfDump   = NRF_P0->PIN_CNF[DUMP_PORT_PIN];
  s.gpioteIntenset = NRF_GPIOTE->INTENSET;
  s.nvicIspr0      = NVIC->ISPR[0];
  s.fpuFpscr       = __get_FPSCR();

  regBufHead = (regBufHead + 1) % MAX_REG_SNAPSHOTS;
  if (regBufCount < MAX_REG_SNAPSHOTS) {
    regBufCount++;
  }
#else
  (void)snapshotId;
  (void)timestamp;
#endif
}

void saveSnapshotsToFlash() {
#if defined(DEBUG) && defined(SNAPSHOT_TO_FLASH)
  InternalFS.begin();
  InternalFS.remove("/regdump.bin");
  Adafruit_LittleFS_Namespace::File f = InternalFS.open("/regdump.bin", Adafruit_LittleFS_Namespace::FILE_O_WRITE);
  if (f) {
    f.write(&regBufCount, sizeof(regBufCount));
    f.write(&regBufHead, sizeof(regBufHead));
    f.write((uint8_t*)regBuffer, sizeof(regBuffer));
    f.close();
  }
#endif
}

void loadSnapshotsFromFlash() {
#if defined(DEBUG) && defined(SNAPSHOT_TO_FLASH)
  InternalFS.begin();
  Adafruit_LittleFS_Namespace::File f = InternalFS.open("/regdump.bin", Adafruit_LittleFS_Namespace::FILE_O_READ);
  if (f) {
    f.read(&regBufCount, sizeof(regBufCount));
    f.read(&regBufHead, sizeof(regBufHead));
    f.read((uint8_t*)regBuffer, sizeof(regBuffer));
    f.close();
  }
#endif
}

void printDebugReadings(uint32_t debugTimestampMs) {
  (void)debugTimestampMs;
#ifdef DEBUG
  Serial.println("\n=== REGISTER SNAPSHOT DUMP ===");
  Serial.print("Captured snapshots: ");
  Serial.println(regBufCount);

  uint8_t startIdx = (regBufCount < MAX_REG_SNAPSHOTS) ? 0 : regBufHead;

  for (uint8_t i = 0; i < regBufCount; i++) {
    uint8_t idx = (startIdx + i) % MAX_REG_SNAPSHOTS;
    const RegSnapshot &s = regBuffer[idx];

    Serial.print("[");
    Serial.print(s.timestampMs / 1000.0f, 3);
    Serial.print("s] ID:");
    Serial.print(s.snapshotId);
    Serial.print(" Loop:");
    Serial.print(s.loopCount);

    Serial.print(" | AdvRun:");
    Serial.print(s.advRunning);
    Serial.print(" AdvOk:");
    Serial.print(s.advStartResult);
    Serial.print(" Skip:");
    Serial.print(s.skipCycles);

    Serial.print(" | SD_En:");
    Serial.print(s.sdEnabled);
    Serial.print(" SD_EvtPend:");
    Serial.print(s.sdEvtPending);
    Serial.print(" RADIO:0x");
    Serial.print(s.radioState, HEX);

    Serial.print(" | RST:0x");
    Serial.print(s.powerResetReas, HEX);
    Serial.print(" DCDC:");
    Serial.print(s.powerDcdc);
    Serial.print(" UART0:0x");
    Serial.print(s.uart0Enable, HEX);
    Serial.print(" HFCLK:0x");
    Serial.print(s.clockHfclkStat, HEX);
    Serial.print(" LFCLK:0x");
    Serial.print(s.clockLfclkStat, HEX);

    Serial.print(" | PIN_CNF:0x");
    Serial.print(s.p0PinCnfDump, HEX);
    Serial.print(" GPIOTE:0x");
    Serial.print(s.gpioteIntenset, HEX);
    Serial.print(" ISPR0:0x");
    Serial.print(s.nvicIspr0, HEX);
    Serial.print(" FPSCR:0x");
    Serial.println(s.fpuFpscr, HEX);
  }
  Serial.println("==============================\n");
#endif
}

void printDumpReadings(const SensorPayload &p, uint32_t sampleTimestampMs, bool didSlowSample) {
  uint32_t epochNow = getCurrentEpochSec();

  // Line 1: Printed every loop (10s in Debug, 60s in Field)
  Serial.print("[");
  Serial.print(sampleTimestampMs / 1000.0f, 3);
  Serial.print("s | Epoch:");
  if (epochNow > 0) {
    Serial.print(epochNow);
  } else {
    Serial.print("UNSYNCED");
  }
  Serial.print("] AMB: ");
  Serial.print(p.ambTemp, 2);
  Serial.print(" C | DBP: ");
  Serial.print(p.dbpTemp, 2);
  Serial.print(" C | R_dev: ");
  if (rDevValid) {
    Serial.print(p.rDev, 4);
    Serial.println(" C/min");
  } else {
    Serial.print("WAIT (");
    Serial.print(dbpCount);
    Serial.println("/3)");
  }

  // Line 2: Printed only when VBAT & SHT41 are sampled (every 30s Debug / 10m Field)
  if (didSlowSample) {
    Serial.print("   -> ENCLOSURE: ");
    Serial.print(p.sht41Temp, 1);
    Serial.print(" C (");
    Serial.print(dailyStats.minTemp, 1);
    Serial.print("..");
    Serial.print(dailyStats.maxTemp, 1);
    Serial.print(") | ");
    Serial.print(p.sht41Humid, 1);
    Serial.print(" %RH (");
    Serial.print(dailyStats.minHumid, 1);
    Serial.print("..");
    Serial.print(dailyStats.maxHumid, 1);
    Serial.print(") | VBAT: ");
    Serial.print(p.batteryVoltage, 3);
    Serial.print(" V (");
    Serial.print(dailyStats.minVbat, 3);
    Serial.print("..");
    Serial.print(dailyStats.maxVbat, 3);
    Serial.println(")");
  }
}


// Prevents nRF52840 FPU exception bits from keeping the CPU awake in WFE/Tickless idle
void clearFpuAndPowerDomains() {
  __set_FPSCR(__get_FPSCR() & ~(0x0000009F));
  (void)__get_FPSCR();
  NVIC_ClearPendingIRQ(FPU_IRQn);
}

// ============================================================================
// 10. SETUP THEN ONTO MAIN LOOP
// ============================================================================
void setup() {
  loopTaskHandle = xTaskGetCurrentTaskHandle();

  configureHardwarePins();
  shutdownOnboardFlash();

  if (isDebugSwitchClosed(false)) {
    enterDumpMode(true);
  } else {
    NRF_UART0->ENABLE = 0;
    // SAFETY BOOT WINDOW: Flashes Red LED for 20 seconds on startup
    for (int i = 0; i < 40; i++) {
      digitalWrite(LED_RED, LOW);
      delay(250);
      digitalWrite(LED_RED, HIGH);
      delay(250);
    }
  }

  Wire.begin();
  setupBLE();

 // sd_power_mode_set(NRF_POWER_MODE_LOWPWR);

  registerSnapshot(0, millis());         // ID 0: Post-BLE Init
  sd_power_reset_reason_clr(0xFFFFFFFF); // SoftDevice-safe way to clear RESETREAS

  if (dumpEnabled) { Serial.println("SETUP DONE -> entering loop()"); Serial.flush(); delay(30); }

  if (!dumpEnabled) {
    armZeroPowerSenseWake();
  }

  nextWakeMs = millis();
}

// ============================================================================
// 11. DRIFT-FREE MAIN LOOP
// ============================================================================
void loop() {
  loopCounter++;
  registerSnapshot(1, millis()); // ID 1: Top of loop (post-sleep wake state)
  handleDumpPinState();

  // Allow on-demand register dump in Dump Mode by sending 'd' over Serial
  if (dumpEnabled && Serial.available()) {
    char c = Serial.read();
    if (c == 'd' || c == 'D') {
      printDebugReadings(millis());
    }
  }

  uint32_t loopStartMs = millis();
  uint32_t activeIntervalMs = (isConnected || dumpEnabled) ? CONNECTED_INTERVAL_MS : LOOP_INTERVAL_MS;
  nextWakeMs = loopStartMs + activeIntervalMs;

  // 1. Sample NTC probes every 60s; sample VBAT & internal SHT41 every 10 mins

  bool didSlowSample = false;
  sampleFastSensors(payload, loopStartMs);

  if (!firstSlowSampleDone || ((uint32_t)(loopStartMs - lastSlowSampleMs) >= SLOW_SENSOR_INTERVAL_MS)) {
    sampleSlowSensors(payload);
    lastSlowSampleMs = loopStartMs;
    firstSlowSampleDone = true;
    didSlowSample = true;
  }
 
  // Write 24-byte struct to GATT Characteristic
  dataChar.write(&payload, sizeof(payload));


  // 2. Push live notifications when connected (Authenticated Field User OR Dump Mode)
  if (isConnected) {
    if (isAuthenticated || dumpEnabled) {
      if (dataChar.notifyEnabled(activeConnHandle)) {
        dataChar.notify(&payload, sizeof(payload));
        if (dumpEnabled) {
          Serial.println("BLE Notification pushed to phone.");
        }
      }
    }
  }

  // 3. Transmit 1.0s beacon every 30s in Field Mode, or stay discoverable in Dump Mode
  if (!isConnected) {
    bluetoothNotConnectedPriorDebug(); // DEBUG
    if (dumpEnabled) {
      if (!Bluefruit.Advertising.isRunning()) {
        lastAdvOk = Bluefruit.Advertising.start(0);
      }
    } else if (bleSkipCycles > 0) {
      bleSkipCycles--; // Silent logging cycle
    } else {
      clearFpuAndPowerDomains();

      registerSnapshot(2, millis()); // ID 2: Immediately BEFORE Field Adv start
      lastAdvOk = Bluefruit.Advertising.start(0);
      registerSnapshot(3, millis()); // ID 3: Immediately AFTER Field Adv start

      uint32_t advStart = millis();
      while (!isConnected && ((int32_t)(millis() - advStart) < (int32_t)ADV_BURST_MS)) {
        delay(20);
      }

      registerSnapshot(4, millis()); // ID 4: End of 1.0s window BEFORE Adv stop

      if (!isConnected) {
        Bluefruit.Advertising.stop();
      } else {
        nextWakeMs = millis() + CONNECTED_INTERVAL_MS;
      }
      saveSnapshotsToFlash();
    }
    bluetoothNotConnectedPostDebug(); // DEBUG
  }

  // 4. Active BLE Session Management (Auth Timeout, Session Timeout & 1-Min Warning)
  if (isConnected) {
    uint32_t elapsed = millis() - connectTimestampMs;

    if (!isAuthenticated && !dumpEnabled) {
      if (elapsed > AUTH_TIMEOUT_MS) {
        Bluefruit.disconnect(activeConnHandle);
        bleSkipCycles = BLE_COOLDOWN;
      }
    } else if (!dumpEnabled) {
      if (!oneMinWarningSent && sessionTimeoutMs > 60000UL && elapsed >= (sessionTimeoutMs - 60000UL)) {
        uint8_t warnByte = CTRL_STATUS_WARN_1MIN;
        if (controlChar.notifyEnabled(activeConnHandle)) {
          controlChar.notify(&warnByte, sizeof(warnByte));
        }
        oneMinWarningSent = true;
      }

      if (elapsed >= sessionTimeoutMs) {
        Bluefruit.disconnect(activeConnHandle);
        bleSkipCycles = BLE_COOLDOWN;
      }
    }
  }

  // Step 5 in loop():
  if (dumpEnabled) {
    setLed(MAGENTA_LED);
    printDumpReadings(payload, loopStartMs, didSlowSample);
    delay(20);
    setLed(ALL_OFF);
  }

  // 6. Low-Power Tickless Sleep
  clearFpuAndPowerDomains();
  registerSnapshot(5, millis()); // ID 5: Immediately BEFORE entering tickless sleep
  ulTaskNotifyTake(pdTRUE, 0);   // Clear any stale wake notification before sleeping
  int32_t sleepDuration = (int32_t)(nextWakeMs - millis());
  if (sleepDuration > 0) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS((uint32_t)sleepDuration));
  }
}

