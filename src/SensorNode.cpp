#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <Adafruit_LSM9DS1.h>
#include <Adafruit_AHRS.h>
#include <Adafruit_Sensor_Calibration.h>
#include <TinyGPS++.h>
#include <esp_task_wdt.h> 
#include <SD.h>
#include <FS.h>

#define SD_CS_PIN 21

// --- Operating Mode Configuration ---
// 1 = Mode 2 (IMU + GPS + SD + E32 Radio TX)
// 0 = Mode 3 (IMU + GPS + SD Local Logging Only, Radio Disabled)
#define ENABLE_RADIO 1

#if ENABLE_RADIO
  #define RXD2 14
  #define TXD2 13
  #define RADIO_BAUD 9600
#endif

bool sdFound = false;
String logFileName = "/temp_flight.csv"; // Temporary name to catch early data
bool isFileRenamed = false;              // Tracks if GPS has locked and renamed the file

// --- E32 Radio Configuration ---


// --- Configuration ---
#define LED_PIN 2 
#define I2C_SDA_PIN 27 //IMU pins
#define I2C_SCL_PIN 25
#define GPS_BAUD 9600
#define RECOVERY_INTERVAL 500 // 0.5 seconds

// --- Global Objects ---
TinyGPSPlus gps;
HardwareSerial SerialGPS(2);
Adafruit_LSM9DS1 lsm = Adafruit_LSM9DS1();
Adafruit_NXPSensorFusion filter;
Adafruit_Sensor_Calibration_EEPROM cal;

// --- State Variables ---
bool imuFound = false;
bool gpsFound = false;
unsigned long lastLedUpdate = 0;
bool ledState = LOW;
unsigned long lastSendTime = 0;
const unsigned long sendInterval = 1000;
unsigned long lastRecoveryAttempt = 0;

float linearAccelX, linearAccelY, linearAccelZ;

enum SystemStatus {
    BOOT,
    GPS_RECOVERY,
    IMU_RECOVERY,
    SD_RECOVERY,
    NORMAL
};

SystemStatus currentStatus = BOOT;
SystemStatus previousStatus = BOOT;
bool blinkingPhase = true;
int ledTransitionCount = 0;  //number of times the LED has switched state in this blinking cycle

void resetLedVariables()
{
    blinkingPhase = true;
    ledTransitionCount = 0;
    lastLedUpdate = millis();
    digitalWrite(LED_PIN, HIGH);
}

int blinkNumberComputer() // it returns the number of blinks (how many times i need to change the state of the LED)
{
    switch (currentStatus)
    {
    case BOOT:
        return 20;
    case GPS_RECOVERY:
        return 8;
    case IMU_RECOVERY:
        return 6;
    case SD_RECOVERY:
        return 4;
    default:
        return 2;
    }
}

void ledStatus()
{

    int blinksNumber = blinkNumberComputer();

    if (previousStatus != currentStatus)
    {
        resetLedVariables();
        previousStatus = currentStatus;
    }

    // for BOOT continuous fast blinking (every 100ms)
    if (currentStatus == BOOT)
    {
        if (millis() - lastLedUpdate >= 100)
        {
            lastLedUpdate = millis();
            digitalWrite(LED_PIN, !digitalRead(LED_PIN));
        }
        return;
    }

    // for NORMAL 1 blink per second
    if (currentStatus == NORMAL)
    {
        if (millis() - lastLedUpdate >= 500)
        {
            lastLedUpdate = millis();
            digitalWrite(LED_PIN, !digitalRead(LED_PIN));
        }
        return;
    }

    if (!blinkingPhase && millis() - lastLedUpdate >= 500) // waits 0.5 sec between one blinking cycle and another
    {
        blinkingPhase = true;
        lastLedUpdate = millis();
        ledTransitionCount = 0;
        digitalWrite(LED_PIN, HIGH);
        return;
    }

    if (blinkingPhase && millis() - lastLedUpdate >= 100) // the actual blinking
    {
        lastLedUpdate = millis();
        ledTransitionCount++;

        if (ledTransitionCount >= blinksNumber)
        {
            blinkingPhase = false;
            ledTransitionCount = 0;
            digitalWrite(LED_PIN, LOW);
            return;
        }

        digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    }
}

void changeSystemStatus(SystemStatus s)
{
    currentStatus = s;
    ledStatus();
}

// --- Recovery Logic ---
void attemptModuleRecovery() {
    if (millis() - lastRecoveryAttempt < RECOVERY_INTERVAL) return;
    lastRecoveryAttempt = millis();

    if (!imuFound) {
        changeSystemStatus(IMU_RECOVERY);
        Serial.println("[RECOVERY] Trying IMU...");
        Wire.end(); 
        Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
        Wire.setTimeOut(50);
        if (lsm.begin()) {
            lsm.setupAccel(lsm.LSM9DS1_ACCELRANGE_2G);
            lsm.setupMag(lsm.LSM9DS1_MAGGAIN_4GAUSS);
            lsm.setupGyro(lsm.LSM9DS1_GYROSCALE_245DPS);
            imuFound = true;
            changeSystemStatus(NORMAL);
            Serial.println("[RECOVERY] IMU Success!");
        }
    }


    if (!sdFound) {
        changeSystemStatus(SD_RECOVERY);
        if (SD.begin(SD_CS_PIN)) {
            sdFound = true;
            changeSystemStatus(NORMAL);
            Serial.println("[RECOVERY] SD Card Success!");
        }
    }
}

void gpsReady() {
    changeSystemStatus(GPS_RECOVERY);
    unsigned long lastStatusPrint = 0;

    while (!gps.location.isValid())
    {
        ledStatus();
        esp_task_wdt_reset();

        while (SerialGPS.available() > 0)
        {
            gps.encode(SerialGPS.read());
        }

        if (millis() - lastStatusPrint >= 1000)
        {
            lastStatusPrint = millis();
            Serial.printf("Waiting for location | Sats: %d\n", gps.satellites.value());
        }
  }
  gpsFound = true;
  Serial.printf("GPS Locked! Lat: %.6f, Lng: %.6f\n", gps.location.lat(), gps.location.lng());
  changeSystemStatus(NORMAL);
}

void setup() {
    ledStatus();
    Serial.begin(115200);
    #if ENABLE_RADIO
        Serial1.setTxBufferSize(512);
        Serial1.begin(RADIO_BAUD, SERIAL_8N1, RXD2, TXD2);
        Serial.println("[MODE] Mode 2 Active: E32 Radio TX ENABLED");
    #else
        Serial.println("[MODE] Mode 3 Active: Standalone Logger (Radio DISABLED)");
    #endif

    // Classic Watchdog Setup (for recovery)
    esp_task_wdt_init(5, true); 
    esp_task_wdt_add(NULL);

    // I2C Setup
    Wire.setPins(I2C_SDA_PIN, I2C_SCL_PIN);
    Wire.begin();
    Wire.setTimeOut(50);

    // Sensor Init
    Serial.print("IMU Init... ");
    if (lsm.begin()) {
        lsm.setupAccel(lsm.LSM9DS1_ACCELRANGE_2G);
        lsm.setupMag(lsm.LSM9DS1_MAGGAIN_4GAUSS);
        lsm.setupGyro(lsm.LSM9DS1_GYROSCALE_245DPS);
        imuFound = true;
        Serial.println("OK");
    } else { Serial.println("FAIL"); }

    cal.begin();
    cal.loadCalibration();
    filter.begin(10); // 10Hz filter

    SerialGPS.setRxBufferSize(1024);
    SerialGPS.begin(GPS_BAUD, SERIAL_8N1, 4, 5);
    delay(250);

    // Configure Adafruit Ultimate GPS (MTK3339 / PA1616S):
    // 1. Output ONLY RMC (lat, lng, knots, course, date, time) and GGA (fix quality, satellites)
    SerialGPS.print("$PMTK314,0,1,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0*28\r\n");
    delay(100);
    // 2. Set update rate to 5 Hz (200 ms) so position/speed stay fresh between 1 Hz sends
    SerialGPS.print("$PMTK220,200*2C\r\n");

    // SD Card Setup
    Serial.print("SD Card Init... ");
    if (SD.begin(SD_CS_PIN)) {
        sdFound = true;
        Serial.println("OK");
        
        // Create CSV Header if the temporary file is new
        File file = SD.open(logFileName, FILE_APPEND);
        if (file && file.size() == 0) {
            file.println("TimeMs,Roll,Pitch,Yaw,AccX,AccY,AccZ,Lat,Lng,Knots,Course,Sats,GPSTime");
        }
        if (file) file.close();
    } else { 
        Serial.println("FAIL - Running without local logging"); 
    }
    
    //start only with gps code here using gps.location.isValid()
    gpsReady();


}

void loop() {
    esp_task_wdt_reset(); // Watchdog setup
    
    ledStatus();
    
    // Recovery if needed
    attemptModuleRecovery();

    // Process IMU
    // Process IMU strictly at 10Hz (every 100ms)
    static unsigned long lastImuTime = 0;
    if (imuFound && (millis() - lastImuTime >= 100)) {
        lastImuTime = millis();
        sensors_event_t a, m, g, t;
        if (lsm.getEvent(&a, &m, &g, &t)) {
            cal.calibrate(a); cal.calibrate(m); cal.calibrate(g); 
            filter.update(g.gyro.x * SENSORS_RADS_TO_DPS, g.gyro.y * SENSORS_RADS_TO_DPS, g.gyro.z * SENSORS_RADS_TO_DPS,
                          a.acceleration.x, a.acceleration.y, a.acceleration.z,
                          m.magnetic.x, m.magnetic.y, m.magnetic.z);
            filter.getLinearAcceleration(&linearAccelX, &linearAccelY, &linearAccelZ);
        } else {
            imuFound = false; 
        }
    }

    // Process GPS: Read everything currently in the buffer
    while (SerialGPS.available() > 0) {
        gps.encode(SerialGPS.read());
    }

    // Live GPS health check: true only when we have a valid fix updated within the last 3 seconds
    bool currentlyValid = gps.time.isValid() && (gps.time.age() < 3000);
    if (gpsFound && !currentlyValid) {
        gpsFound = false;
        Serial.println("[WARNING] GPS fix lost or stale!");
        while (true)
        {
            /* code */
        }
        
        
    } else if (!gpsFound && currentlyValid) {
        gpsFound = true;
        gpsReady();
        Serial.println("[RECOVERY] GPS fix active!");
    }

    // Send Data
    // Send Data (Restored to the original CAN-style batch timing)
    if (millis() - lastSendTime >= sendInterval) { // sendInterval is 500
        lastSendTime = millis();

        if (imuFound) {
            #if ENABLE_RADIO
                Serial1.printf("IMU_X,%.2f,%.2f\n", filter.getRoll(), linearAccelX);
                delayMicroseconds(500);
                Serial1.printf("IMU_Y,%.2f,%.2f\n", filter.getPitch(), linearAccelY);
                delayMicroseconds(500);
                Serial1.printf("IMU_Z,%.2f,%.2f\n", filter.getYaw(), linearAccelZ);
                delayMicroseconds(500);
            #endif
            Serial.printf("IMU_X,%.2f,%.2f\n", filter.getRoll(), linearAccelX);
            Serial.printf("IMU_Y,%.2f,%.2f\n", filter.getPitch(), linearAccelY);
            Serial.printf("IMU_Z,%.2f,%.2f\n", filter.getYaw(), linearAccelZ);
        }

        if (gpsFound) {
            #if ENABLE_RADIO
                Serial1.printf("GPS_POS,%.6f,%.6f\n", gps.location.lat(), gps.location.lng());
                delayMicroseconds(500);
                Serial1.printf("GPS_MOT,%.2f,%.2f\n", gps.speed.knots(), gps.course.deg());
                delayMicroseconds(500);
                Serial1.printf("GPS_INFO,%d,%d\n", gps.satellites.value(), gps.time.value());
            #endif
            Serial.printf("GPS_POS,%.6f,%.6f\n", gps.location.lat(), gps.location.lng());
            Serial.printf("GPS_MOT,%.2f,%.2f\n", gps.speed.knots(), gps.course.deg());
            Serial.printf("GPS_INFO,%d,%d\n", gps.satellites.value(), gps.time.value());
        }

        // --- 2. SD Card CSV Logging (With on-the-fly Renaming) ---
        if (sdFound) {
            
            // STEP A: Rename the file the moment GPS time becomes valid
            if (!isFileRenamed && gps.date.isValid() && gps.time.isValid() && gps.date.year() > 2000) {
                char newName[32];
                // Formats name as: /YYYYMMDD_HHMM.csv
                sprintf(newName, "/%04d%02d%02d_%02d%02d.csv", 
                        gps.date.year(), gps.date.month(), gps.date.day(), 
                        gps.time.hour(), gps.time.minute());
                
                // Physically rename the file on the SD Card
                if (SD.rename(logFileName, newName)) {
                    logFileName = String(newName); // Update the variable to the new path
                    isFileRenamed = true;          // Stop checking
                    Serial.println(">>> SD Log Renamed to: " + logFileName);
                }
            }

            // STEP B: Write the data to whatever the current filename is
            File file = SD.open(logFileName, FILE_APPEND);
            if (file) {
                file.printf("%lu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.6f,%.6f,%.2f,%.2f,%d,%d\n",
                    millis(),
                    imuFound ? filter.getRoll() : 0.0,
                    imuFound ? filter.getPitch() : 0.0,
                    imuFound ? filter.getYaw() : 0.0,
                    imuFound ? linearAccelX : 0.0,
                    imuFound ? linearAccelY : 0.0,
                    imuFound ? linearAccelZ : 0.0,
                    gpsFound ? gps.location.lat() : 0.0,
                    gpsFound ? gps.location.lng() : 0.0,
                    gpsFound ? gps.speed.knots() : 0.0,
                    gpsFound ? gps.course.deg() : 0.0,
                    gpsFound ? gps.satellites.value() : 0,
                    gpsFound ? gps.time.value() : 0
                );
                file.close(); 
            } else {
                sdFound = false; // Mark for recovery if card is shaken loose
            }
        }
    }
}