#include <Arduino.h>
#include <Wire.h>
#include <BH1750.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLE2902.h>
#include <cmath>

constexpr int SDA_PIN = 4;
constexpr int SCL_PIN = 5;
constexpr int BATTERY_ADC_PIN = 0;
// Ngo vao keo xuong muc LOW qua ngo ra opto khi CHRG cua TP4056 dang hoat dong.
constexpr int CHARGE_STATUS_PIN = 1;
constexpr uint8_t BH1750_ADDRESS = 0x23;
constexpr uint8_t OLED_ADDRESS = 0x3C;
constexpr int OLED_WIDTH = 128;
constexpr int OLED_HEIGHT = 32;

constexpr uint32_t SAMPLE_INTERVAL_MS = 250;
constexpr uint32_t REPORT_INTERVAL_MS = 1000;
constexpr uint32_t BATTERY_FRAME_MS = 500;
constexpr int CHARGE_ANIMATION_STOP_PERCENT = 95;

// Moc hien thi uoc tinh cho mot cell Li-ion 18650 sac den 4.2 V.
constexpr float BATTERY_EMPTY_V = 3.30f;
constexpr float BATTERY_FULL_V = 4.20f;
// Dat false neu chua lap mach chia ap.
constexpr bool BATTERY_ADC_ENABLED = true;
// Diem do pin -> R -> GPIO0 -> R -> GND. Hai dien tro bang nhau.
constexpr float BATTERY_DIVIDER_GAIN = 2.0f;

constexpr char BLE_NAME[] = "LUX-METER-C3";
constexpr char LUX_SERVICE_UUID[] = "12345678-1234-1234-1234-123456789001";
constexpr char LUX_CHARACTERISTIC_UUID[] = "12345678-1234-1234-1234-123456789002";
constexpr char UART_SERVICE_UUID[] = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";
constexpr char UART_RX_UUID[] = "6e400002-b5a3-f393-e0a9-e50e24dcca9e";
constexpr char UART_TX_UUID[] = "6e400003-b5a3-f393-e0a9-e50e24dcca9e";

BH1750 lightMeter;
Adafruit_SSD1306 display(OLED_WIDTH, OLED_HEIGHT, &Wire, -1);
BLEServer *bleServer = nullptr;
BLECharacteristic *luxCharacteristic = nullptr;
BLECharacteristic *uartTx = nullptr;

bool oledReady = false;
bool luxReady = false;
float measuredLux = NAN;
float batteryAdcV = NAN;
float batteryV = NAN;
uint32_t lastSample = 0;
uint32_t lastReport = 0;

void setupBle() {
  BLEDevice::init(BLE_NAME);
  bleServer = BLEDevice::createServer();
  bleServer->advertiseOnDisconnect(true);
  BLEService *service = bleServer->createService(LUX_SERVICE_UUID);
  luxCharacteristic = service->createCharacteristic(
      LUX_CHARACTERISTIC_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  luxCharacteristic->addDescriptor(new BLE2902());
  luxCharacteristic->setValue("N/A");
  service->start();

  BLEService *uartService = bleServer->createService(UART_SERVICE_UUID);
  uartService->createCharacteristic(
      UART_RX_UUID, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  uartTx = uartService->createCharacteristic(UART_TX_UUID, BLECharacteristic::PROPERTY_NOTIFY);
  uartTx->addDescriptor(new BLE2902());
  uartService->start();

  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  advertising->addServiceUUID(UART_SERVICE_UUID);
  advertising->setScanResponse(true);
  BLEDevice::startAdvertising();
}

bool sampleLux() {
  if (!luxReady || !lightMeter.measurementReady(true)) return false;

  const float measured = lightMeter.readLightLevel();
  if (!std::isfinite(measured) || measured < 0.0f) {
    luxReady = false;
    measuredLux = NAN;
  } else {
    measuredLux = measured;
  }
  return true;
}

void publishLux(bool bleConnected) {
  if (!std::isfinite(measuredLux)) {
    luxCharacteristic->setValue("N/A");
    if (bleConnected) luxCharacteristic->notify();
    return;
  }

  char line[20];
  const int length = snprintf(line, sizeof(line), "%.2f\n", measuredLux);
  if (length < 2 || length >= int(sizeof(line))) return;
  const auto *bytes = reinterpret_cast<const uint8_t *>(line);
  // Giu dinh dang so cu va them xuong dong cho ung dung BLE UART.
  luxCharacteristic->setValue(bytes, length - 1);
  if (bleConnected) {
    luxCharacteristic->notify();
    uartTx->setValue(bytes, length);
    uartTx->notify();
  }
}

void updateBattery() {
  if (!BATTERY_ADC_ENABLED) return;

  constexpr int readings = 16;
  uint32_t sumMillivolts = 0;
  for (int i = 0; i < readings; ++i) {
    sumMillivolts += analogReadMilliVolts(BATTERY_ADC_PIN);
  }
  batteryAdcV = sumMillivolts / (1000.0f * readings);
  const float voltage = batteryAdcV * BATTERY_DIVIDER_GAIN;
  // Bo qua gia tri khi dau do bi ngat hoac dang do nham duong 5 V.
  if (voltage < 2.5f || voltage > 4.35f) {
    batteryV = NAN;
  } else if (std::isfinite(batteryV)) {
    batteryV += 0.2f * (voltage - batteryV);
  } else {
    batteryV = voltage;
  }
}

int batteryPercent() {
  const float percent = 100.0f * (batteryV - BATTERY_EMPTY_V) /
                        (BATTERY_FULL_V - BATTERY_EMPTY_V);
  return int(lroundf(constrain(percent, 0.0f, 100.0f)));
}

void drawBatteryBars(uint32_t now, bool charging) {
  static int previousChargeLevel = 0;
  static uint32_t chargeAnimationStart = 0;

  const bool batteryKnown = std::isfinite(batteryV);
  const int percent = batteryKnown ? batteryPercent() : 0;
  int filled = (percent + 19) / 20;
  int visible = 5;

  if (charging && batteryKnown) {
    const int first = max(1, filled);
    if (first != previousChargeLevel) {
      chargeAnimationStart = now;
      previousChargeLevel = first;
    }

    filled = 0;
    if (percent < CHARGE_ANIMATION_STOP_PERCENT) {
      const uint32_t frame = (now - chargeAnimationStart) / BATTERY_FRAME_MS;
      if (first == 5) {
        visible = frame % 2 == 0 ? 5 : 0;
      } else {
        visible = first + frame % (6 - first);
      }
    }
  } else {
    previousChargeLevel = 0;
    if (filled == 1 && (now / BATTERY_FRAME_MS) % 2 != 0) filled = 0;
  }

  for (int i = 0; i < visible; ++i) {
    const int x = i * 8;
    display.drawRect(x, 25, 7, 7, SSD1306_WHITE);
    if (i < filled) display.fillRect(x + 1, 26, 5, 5, SSD1306_WHITE);
  }
  if (!batteryKnown) {
    display.setCursor(43, 24);
    display.print("?");
  }
}

void updateOled(bool bleConnected, uint32_t now) {
  if (!oledReady) return;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("LUX METER");
  display.setCursor(104, 0);
  display.print(bleConnected ? "BLE+" : "BLE");

  display.setCursor(0, 8);
  display.setTextSize(2);
  if (std::isfinite(measuredLux)) {
    display.print(measuredLux, 2);
  } else {
    display.print("--");
  }
  display.setTextSize(1);
  display.print(" lx");

  drawBatteryBars(now, digitalRead(CHARGE_STATUS_PIN) == LOW);
  display.setCursor(86, 25);
  if (!luxReady) {
    display.print("BH ERR");
  }
  display.display();
}

void report() {
  char luxText[20] = "N/A";
  if (std::isfinite(measuredLux)) {
    snprintf(luxText, sizeof(luxText), "%.2f", measuredLux);
  }

  if (std::isfinite(batteryV)) {
    Serial.printf("Lux: %s lx | Pin: %.3f V (~%d%%)\n",
                  luxText, batteryV, batteryPercent());
  } else if (std::isfinite(batteryAdcV)) {
    Serial.printf("Lux: %s lx | Pin: N/A | GPIO0: %.3f V\n",
                  luxText, batteryAdcV);
  } else {
    Serial.printf("Lux: %s lx | Pin: N/A\n", luxText);
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(CHARGE_STATUS_PIN, INPUT_PULLUP);
  if (BATTERY_ADC_ENABLED) {
    analogSetPinAttenuation(BATTERY_ADC_PIN, ADC_11db);
  }
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);

  Wire.beginTransmission(OLED_ADDRESS);
  oledReady = Wire.endTransmission() == 0 &&
              display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS, true, false);
  if (!oledReady) Serial.println("Khong tim thay OLED tai 0x3C");

  luxReady = lightMeter.begin(BH1750::CONTINUOUS_HIGH_RES_MODE_2,
                              BH1750_ADDRESS, &Wire);
  updateOled(false, millis());
  setupBle();
}

void loop() {
  const uint32_t now = millis();
  if (now - lastSample < SAMPLE_INTERVAL_MS) {
    delay(1);
    return;
  }
  lastSample = now;
  const bool bleConnected = bleServer->getConnectedCount() > 0;
  if (sampleLux()) publishLux(bleConnected);
  if (now - lastReport >= REPORT_INTERVAL_MS) {
    lastReport = now;
    if (!luxReady) {
      luxReady = lightMeter.begin(BH1750::CONTINUOUS_HIGH_RES_MODE_2,
                                  BH1750_ADDRESS, &Wire);
    }
    updateBattery();
    report();
  }
  updateOled(bleConnected, now);
}
