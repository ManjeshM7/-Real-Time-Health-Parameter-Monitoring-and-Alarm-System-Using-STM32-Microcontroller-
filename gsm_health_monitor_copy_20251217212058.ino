// I2C LCD 0x27 + MAX30102 + DS18B20 + ECG + Bluetooth + SIM900A SMS Alert
// Added: SMS alert to 7483918083 when temperature exceeds 37°C
// SIM900A on SoftwareSerial (PA0 RX, PA1 TX)
// SIM900A: VCC=5V (or 3.7-4.2V), needs 2A power supply, separate from STM32

#include <Wire.h>
#include "MAX30105.h"
#include "spo2_algorithm.h"
#include <LiquidCrystal_I2C.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <SoftwareSerial.h>

#define LCD_ADDR 0x27
LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);

MAX30105 particleSensor;

const int BUF_SZ = 50;
uint32_t irBuffer[BUF_SZ];
uint32_t redBuffer[BUF_SZ];

#define ONE_WIRE_BUS PA8
OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature ds18b20(&oneWire);

#define ECG_PIN A0
#define BUZZER_PIN PB3

// SIM900A on SoftwareSerial
// GSM_RX connects to SIM900A TX
// GSM_TX connects to SIM900A RX
#define GSM_RX PA0
#define GSM_TX PA1
SoftwareSerial GSM(GSM_RX, GSM_TX);

// SMS settings
const char PHONE_NUMBER[] = "7483918083";
const unsigned long SMS_COOLDOWN_MS = 300000UL; // 5 minutes between SMS
unsigned long lastSmsTime = 0;
bool smsAlertSent = false;

// Buzzer timing variables
unsigned long buzzerStartTime = 0;
bool buzzerActive = false;
const unsigned long BUZZER_DURATION_MS = 10000UL; // 10 seconds

// HC-05 on Serial1 → PA9 TX, PA10 RX
#define BT Serial1
const unsigned long LOOP_DELAY_MS = 2500UL;

void setup() {
  // I2C
  Wire.begin();  // PB7 SDA, PB6 SCL

  // LCD
  lcd.init();
  lcd.backlight();
  lcd.clear();

  // MAX30102
  if (!particleSensor.begin(Wire, I2C_SPEED_FAST)) {
    lcd.setCursor(0,0); lcd.print(F("MAX30102 ERR"));
    while (1) delay(500);
  }
  particleSensor.setup();
  particleSensor.setPulseAmplitudeRed(0x1F);
  particleSensor.setPulseAmplitudeIR(0x1F);

  // Temp sensor
  ds18b20.begin();

  // Buzzer setup
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  // Bluetooth on Serial1 (HC-05 default = 9600)
  BT.begin(9600);

  // GSM on SoftwareSerial (SIM900A default = 9600)
  GSM.begin(9600);
  
  lcd.setCursor(0, 0); lcd.print(F("Init SIM900A..."));
  delay(3000); // SIM900A needs time to power up
  
  // Initialize SIM900A module
  initGSM();

  lcd.clear();
  lcd.setCursor(0, 0); lcd.print(F("Ready"));
  delay(300);
  lcd.clear();
}

void initGSM() {
  // Send AT commands to initialize SIM900A
  GSM.println(F("AT"));
  delay(1000);
  clearGSMBuffer();
  
  // Check signal strength
  GSM.println(F("AT+CSQ"));
  delay(500);
  clearGSMBuffer();
  
  GSM.println(F("AT+CMGF=1")); // Set SMS text mode
  delay(500);
  clearGSMBuffer();
  
  GSM.println(F("AT+CNMI=0,0,0,0,0")); // Disable unsolicited SMS notifications
  delay(500);
  clearGSMBuffer();
  
  GSM.println(F("AT+CSCS=\"GSM\"")); // Set character set
  delay(500);
  clearGSMBuffer();
}

void clearGSMBuffer() {
  while(GSM.available()) {
    GSM.read();
  }
}

void sendSMS(int hr, int spo2, int temp_int, int ecg) {
  lcd.setCursor(0, 0);
  lcd.print(F("Sending SMS...  "));
  
  // Set SMS text mode
  GSM.println(F("AT+CMGF=1"));
  delay(1000);
  clearGSMBuffer();
  
  // Set recipient number (for India, use +91 prefix)
  GSM.print(F("AT+CMGS=\"+91"));
  GSM.print(PHONE_NUMBER);
  GSM.println(F("\""));
  delay(1000);
  
  // Compose message
  GSM.print(F("ALERT! Temp High: "));
  GSM.print(temp_int);
  GSM.print(F("C | HR:"));
  GSM.print(hr);
  GSM.print(F(" | SpO2:"));
  GSM.print(spo2);
  GSM.print(F("% | ECG:"));
  GSM.print(ecg);
  
  // Send Ctrl+Z to send SMS (ASCII 26)
  GSM.write(26);
  delay(6000); // SIM900A needs time to send SMS
  
  clearGSMBuffer();
  
  lcd.setCursor(0, 0);
  lcd.print(F("SMS Sent!       "));
  delay(1000);
}

void sendBluetoothLine(int hr, int spo2, int temp_int, int ecg, bool alarm) {
  char buf[48];
  int n = 0;
  n += snprintf(buf + n, sizeof(buf) - n, "H:%d,", hr);
  n += snprintf(buf + n, sizeof(buf) - n, "S:%d,", spo2);
  n += snprintf(buf + n, sizeof(buf) - n, "T:%d,", temp_int);
  n += snprintf(buf + n, sizeof(buf) - n, "E:%d,", ecg);
  n += snprintf(buf + n, sizeof(buf) - n, "A:%d\n", alarm ? 1 : 0);
  BT.print(buf);
}

void loop() {
  // collect samples (blocking)
  for (int i = 0; i < BUF_SZ; i++) {
    while (!particleSensor.available()) { particleSensor.check(); delay(1); }
    redBuffer[i] = (uint32_t)particleSensor.getRed();
    irBuffer[i]  = (uint32_t)particleSensor.getIR();
    particleSensor.nextSample();
  }

  int32_t spo2 = 0, hr = 0;
  int8_t vS = 0, vH = 0;

  maxim_heart_rate_and_oxygen_saturation(irBuffer, BUF_SZ, redBuffer, &spo2, &vS, &hr, &vH);

  ds18b20.requestTemperatures();
  float temp_f = ds18b20.getTempCByIndex(0);
  bool haveTemp = true;
  if (temp_f == DEVICE_DISCONNECTED_C) {
    haveTemp = false;
    temp_f = 0.0;
  }
  int temp_int = (int)round(temp_f);

  int ecg = analogRead(ECG_PIN);

  bool alarm = false;
  if (vH && (hr < 50 || hr > 120)) alarm = true;
  if (vS && (spo2 < 92)) alarm = true;
  if (haveTemp && temp_int >= 38) alarm = true;

  // SMS Alert Logic - Send when temp > 37°C
  if (haveTemp && temp_int > 37) {
    unsigned long currentTime = millis();
    // Send SMS only if cooldown period has passed
    if (!smsAlertSent || (currentTime - lastSmsTime >= SMS_COOLDOWN_MS)) {
      sendSMS(vH ? hr : 0, vS ? (int)spo2 : 0, temp_int, ecg);
      lastSmsTime = currentTime;
      smsAlertSent = true;
    }
  } else {
    // Reset SMS alert flag when temperature is normal
    smsAlertSent = false;
  }

  // Control buzzer based on temperature (10 seconds only)
  if (haveTemp && temp_int > 38) {
    if (!buzzerActive) {
      digitalWrite(BUZZER_PIN, HIGH);
      buzzerStartTime = millis();
      buzzerActive = true;
    } else {
      if (millis() - buzzerStartTime >= BUZZER_DURATION_MS) {
        digitalWrite(BUZZER_PIN, LOW);
        buzzerActive = false;
      }
    }
  } else {
    digitalWrite(BUZZER_PIN, LOW);
    buzzerActive = false;
  }

  // Display
  lcd.setCursor(0,0);
  if (vH && vS) {
    lcd.print(F("H:")); lcd.print(hr);
    lcd.print(F(" S:")); lcd.print((int)spo2);
  } else if (vH) {
    lcd.print(F("H:")); lcd.print(hr); lcd.print(F(" S:--"));
  } else if (vS) {
    lcd.print(F("H:-- S:")); lcd.print((int)spo2);
  } else {
    lcd.print(F("H:-- S:--      "));
  }

  lcd.setCursor(0,1);
  if (!haveTemp) {
    lcd.print(F("T:-- "));
  } else {
    lcd.print(F("T:")); lcd.print(temp_int); lcd.print(F("C "));
  }
  lcd.print(F("E:")); lcd.print(ecg);

  sendBluetoothLine(vH ? hr : 0, vS ? (int)spo2 : 0, haveTemp ? temp_int : 0, ecg, alarm);

  // handle simple BT commands (non-blocking)
  if (BT.available()) {
    String cmd = BT.readStringUntil('\n');
    cmd.trim();
    if (cmd.equalsIgnoreCase("REQ_NOW")) {
      sendBluetoothLine(vH ? hr : 0, vS ? (int)spo2 : 0, haveTemp ? temp_int : 0, ecg, alarm);
    } else {
      BT.print(F("ERR\n"));
    }
  }

  delay(LOOP_DELAY_MS);

  // clear LCD lines
  lcd.setCursor(0,0); lcd.print(F("                "));
  lcd.setCursor(0,1); lcd.print(F("                "));
}