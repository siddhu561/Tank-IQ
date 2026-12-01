
#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <NewPing.h>

// ==========================================
// CONFIGURATION
// ==========================================

const char* WIFI_SSID = "YOUR_SSID";
const char* WIFI_PASSWORD = "YOUR_PASSWORD";

const char* MQTT_SERVER = "broker.hivemq.com";
const int MQTT_PORT = 1883;
const char* MQTT_USER = "";
const char* MQTT_PASSWORD = "";
const char* MQTT_CLIENT_ID = "AquaGuard_Building_A";

const char* TOPIC_STATUS = "aquaguard/buildingA/pump/status";
const char* TOPIC_RUNTIME = "aquaguard/buildingA/pump/runtime_str";
const char* TOPIC_ACTIVE = "aquaguard/buildingA/pump/active";
const char* TOPIC_SUMP = "aquaguard/buildingA/sump/level";
const char* TOPIC_OH = "aquaguard/buildingA/oh/level";
const char* TOPIC_COMMAND = "aquaguard/buildingA/cmd";
const char* TOPIC_ERROR = "aquaguard/buildingA/error";

#define SUMP_TRIG_PIN 13
#define SUMP_ECHO_PIN 12

#define OH_TRIG_PIN 14
#define OH_ECHO_PIN 27

#define PUMP1_RELAY 25
#define PUMP2_RELAY 26
#define PUMP3_RELAY 33

#define START_BTN 34
#define STOP_BTN 35

#define LCD_ADDRESS 0x27
#define LCD_COLUMNS 16
#define LCD_ROWS 2

const int MAX_DISTANCE = 400;

const int SUMP_EMPTY_CM = 300;
const int SUMP_FULL_CM = 50;

const int OH_EMPTY_CM = 200;
const int OH_FULL_CM = 20;

const int AUTO_START_LEVEL = 20;
const int AUTO_STOP_LEVEL = 95;
const int DRY_RUN_LEVEL = 10;
const int MIN_START_SUMP_LEVEL = 15;

const unsigned long SENSOR_INTERVAL = 500;
const unsigned long TELEMETRY_INTERVAL = 2000;
const unsigned long DISPLAY_INTERVAL = 500;
const unsigned long DEBOUNCE_TIME = 50;
const unsigned long MQTT_RECONNECT_INTERVAL = 3000;

// ==========================================
// OBJECTS
// ==========================================

NewPing sonarSump(SUMP_TRIG_PIN, SUMP_ECHO_PIN, MAX_DISTANCE);
NewPing sonarOH(OH_TRIG_PIN, OH_ECHO_PIN, MAX_DISTANCE);

WiFiClient espClient;
PubSubClient mqttClient(espClient);

LiquidCrystal_I2C lcd(LCD_ADDRESS, LCD_COLUMNS, LCD_ROWS);

// ==========================================
// GLOBAL VARIABLES
// ==========================================

const int relayPins[3] = {
    PUMP1_RELAY,
    PUMP2_RELAY,
    PUMP3_RELAY
};

int sumpLevelPercent = 0;
int ohLevelPercent = 0;

int activePump = 0;

bool sumpValid = false;
bool ohValid = false;

bool pumpRunning = false;
bool systemEnabled = true;

unsigned long pumpStartTime = 0;
unsigned long accumulatedRuntime = 0;

unsigned long lastSensorRead = 0;
unsigned long lastTelemetry = 0;
unsigned long lastDisplay = 0;
unsigned long lastReconnect = 0;

unsigned long startDebounce = 0;
unsigned long stopDebounce = 0;

int lastStartState = HIGH;
int lastStopState = HIGH;

int stableStartState = HIGH;
int stableStopState = HIGH;

char errorMessage[32] = "";

// ==========================================
// SENSOR FUNCTIONS
// ==========================================

int calculatePercentage(int distance, int emptyDistance, int fullDistance) {
    int percentage = map(distance, emptyDistance, fullDistance, 0, 100);
    return constrain(percentage, 0, 100);
}

void readWaterLevels() {
    if (millis() - lastSensorRead < SENSOR_INTERVAL) return;

    lastSensorRead = millis();

    int sumpDistance = sonarSump.ping_cm();

    delay(60);

    int ohDistance = sonarOH.ping_cm();

    sumpValid = sumpDistance > 0;
    ohValid = ohDistance > 0;

    if (sumpValid) {
        sumpLevelPercent = calculatePercentage(
            sumpDistance,
            SUMP_EMPTY_CM,
            SUMP_FULL_CM
        );
    }

    if (ohValid) {
        ohLevelPercent = calculatePercentage(
            ohDistance,
            OH_EMPTY_CM,
            OH_FULL_CM
        );
    }
}

// ==========================================
// PUMP CONTROL FUNCTIONS
// ==========================================

void allPumpsOff() {
    for (int i = 0; i < 3; i++) {
        digitalWrite(relayPins[i], HIGH);
    }
}

void activatePump(int pump) {
    allPumpsOff();

    if (pump >= 1 && pump <= 3) {
        digitalWrite(relayPins[pump - 1], LOW);
    }
}

void startPumpSequence() {
    if (pumpRunning) return;

    if (!sumpValid || !ohValid) {
        publishMqttError("SENSOR_ERROR");
        return;
    }

    if (sumpLevelPercent <= DRY_RUN_LEVEL) {
        publishMqttError("DRY_RUN_PREVENTED");
        return;
    }

    activePump++;

    if (activePump > 3) {
        activePump = 1;
    }

    activatePump(activePump);

    pumpRunning = true;
    pumpStartTime = millis();

    errorMessage[0] = '\0';

    publishTelemetry();
}

void stopPumpSequence() {
    allPumpsOff();

    if (!pumpRunning) return;

    accumulatedRuntime += millis() - pumpStartTime;

    pumpRunning = false;

    publishTelemetry();
}

unsigned long getRuntime() {
    unsigned long total = accumulatedRuntime;

    if (pumpRunning) {
        total += millis() - pumpStartTime;
    }

    return total / 1000;
}

void updatePumpSafety() {
    if (!pumpRunning) return;

    if (!sumpValid || !ohValid) {
        strcpy(errorMessage, "SENSOR_ERROR");
        stopPumpSequence();
        return;
    }

    if (sumpLevelPercent < DRY_RUN_LEVEL) {
        strcpy(errorMessage, "DRY_RUN_STOP");
        stopPumpSequence();
        return;
    }

    if (ohLevelPercent > AUTO_STOP_LEVEL) {
        stopPumpSequence();
    }
}

// ==========================================
// BUTTON FUNCTIONS
// ==========================================

void handleManualButtons() {
    int readingStart = digitalRead(START_BTN);
    int readingStop = digitalRead(STOP_BTN);

    if (readingStart != lastStartState) {
        startDebounce = millis();
    }

    if (readingStop != lastStopState) {
        stopDebounce = millis();
    }

    if (millis() - startDebounce > DEBOUNCE_TIME) {
        if (readingStart != stableStartState) {
            stableStartState = readingStart;

            if (stableStartState == LOW) {
                startPumpSequence();
            }
        }
    }

    if (millis() - stopDebounce > DEBOUNCE_TIME) {
        if (readingStop != stableStopState) {
            stableStopState = readingStop;

            if (stableStopState == LOW) {
                stopPumpSequence();
            }
        }
    }

    lastStartState = readingStart;
    lastStopState = readingStop;
}

// ==========================================
// WIFI FUNCTIONS
// ==========================================

void setupWiFi() {
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    unsigned long startTime = millis();

    while (WiFi.status() != WL_CONNECTED &&
           millis() - startTime < 15000) {
        delay(250);
    }

    if (WiFi.status() == WL_CONNECTED) {
        Serial.print("WiFi Connected: ");
        Serial.println(WiFi.localIP());
    } else {
        Serial.println("WiFi Connection Failed");
    }
}

// ==========================================
// MQTT FUNCTIONS
// ==========================================

void mqttCallback(char* topic, byte* payload, unsigned int length) {
    if (strcmp(topic, TOPIC_COMMAND) != 0) return;

    char command[16];

    if (length >= sizeof(command)) return;

    memcpy(command, payload, length);
    command[length] = '\0';

    if (strcmp(command, "START") == 0) {
        startPumpSequence();
    }
    else if (strcmp(command, "STOP") == 0) {
        stopPumpSequence();
    }
    else if (strcmp(command, "AUTO") == 0) {
        systemEnabled = true;
    }
    else if (strcmp(command, "MANUAL") == 0) {
        systemEnabled = false;
    }
}

void reconnectMQTT() {
    if (WiFi.status() != WL_CONNECTED) {
        setupWiFi();
    }

    if (WiFi.status() != WL_CONNECTED) return;

    if (mqttClient.connect(
        MQTT_CLIENT_ID,
        MQTT_USER,
        MQTT_PASSWORD
    )) {
        Serial.println("MQTT Connected");
        mqttClient.subscribe(TOPIC_COMMAND);
    }
}

void publishMqttError(const char* message) {
    Serial.print("ERROR: ");
    Serial.println(message);

    if (mqttClient.connected()) {
        mqttClient.publish(TOPIC_ERROR, message);
    }
}

void publishTelemetry() {
    if (!mqttClient.connected()) return;

    char buffer[24];

    mqttClient.publish(
        TOPIC_STATUS,
        pumpRunning ? "STARTED" : "STOPPED"
    );

    unsigned long runtime = getRuntime();

    unsigned long hours = runtime / 3600;
    unsigned long minutes = (runtime % 3600) / 60;
    unsigned long seconds = runtime % 60;

    snprintf(
        buffer,
        sizeof(buffer),
        "%02lu:%02lu:%02lu",
        hours,
        minutes,
        seconds
    );

    mqttClient.publish(TOPIC_RUNTIME, buffer);

    snprintf(buffer, sizeof(buffer), "%d", activePump);
    mqttClient.publish(TOPIC_ACTIVE, buffer);

    snprintf(buffer, sizeof(buffer), "%d", sumpLevelPercent);
    mqttClient.publish(TOPIC_SUMP, buffer);

    snprintf(buffer, sizeof(buffer), "%d", ohLevelPercent);
    mqttClient.publish(TOPIC_OH, buffer);
}

// ==========================================
// LCD FUNCTIONS
// ==========================================

void updateLCDDisplay() {
    if (millis() - lastDisplay < DISPLAY_INTERVAL) return;

    lastDisplay = millis();

    char line1[17];
    char line2[17];

    if (pumpRunning) {
        snprintf(line1, sizeof(line1), "P%d RUNNING", activePump);
    } else {
        snprintf(line1, sizeof(line1), "PUMP STOPPED");
    }

    if (!sumpValid || !ohValid) {
        snprintf(line2, sizeof(line2), "SENSOR ERROR");
    } else {
        snprintf(
            line2,
            sizeof(line2),
            "S:%3d%% OH:%3d%%",
            sumpLevelPercent,
            ohLevelPercent
        );
    }

    lcd.setCursor(0, 0);
    lcd.print("                ");
    lcd.setCursor(0, 0);
    lcd.print(line1);

    lcd.setCursor(0, 1);
    lcd.print("                ");
    lcd.setCursor(0, 1);
    lcd.print(line2);
}

// ==========================================
// AUTOMATIC CONTROL
// ==========================================

void automaticPumpControl() {
    if (!systemEnabled) return;

    if (!sumpValid || !ohValid) return;

    if (!pumpRunning) {
        if (ohLevelPercent < AUTO_START_LEVEL &&
            sumpLevelPercent > MIN_START_SUMP_LEVEL) {
            startPumpSequence();
        }
    }
}

// ==========================================
// SETUP
// ==========================================

void setup() {
    Serial.begin(115200);

    Wire.begin();

    for (int i = 0; i < 3; i++) {
        pinMode(relayPins[i], OUTPUT);
    }

    allPumpsOff();

    pinMode(START_BTN, INPUT);
    pinMode(STOP_BTN, INPUT);

    lcd.init();
    lcd.backlight();
    lcd.clear();

    lcd.setCursor(0, 0);
    lcd.print("AquaGuard Pro");

    lcd.setCursor(0, 1);
    lcd.print("Initializing");

    setupWiFi();

    mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
    mqttClient.setCallback(mqttCallback);

    readWaterLevels();

    delay(1000);

    lcd.clear();

    Serial.println("AquaGuard Pro Ready");
}

// ==========================================
// MAIN LOOP
// ==========================================

void loop() {
    if (!mqttClient.connected()) {
        if (millis() - lastReconnect >= MQTT_RECONNECT_INTERVAL) {
            lastReconnect = millis();
            reconnectMQTT();
        }
    }

    mqttClient.loop();

    readWaterLevels();

    handleManualButtons();

    updatePumpSafety();

    automaticPumpControl();

    if (errorMessage[0] != '\0') {
        publishMqttError(errorMessage);
        errorMessage[0] = '\0';
    }

    updateLCDDisplay();

    if (millis() - lastTelemetry >= TELEMETRY_INTERVAL) {
        lastTelemetry = millis();
        publishTelemetry();
    }
}
