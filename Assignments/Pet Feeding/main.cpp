
#include <Arduino.h>
#include <Wire.h>
#include <HX711.h>
#include <U8g2lib.h>
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>

// EE 470 - Smart Pet Feeding Monitor
// Integrated firmware - Test 10

// Hardware connections
const int HX711_DOUT = D6;
const int HX711_SCK = D7;
const int IR_PIN = D5;
const int REFILL_PIN = D3;

// Scale settings
const float CALIBRATION_FACTOR = 337.35;
const float MIN_CONSUMPTION = 3.0;
const float MIN_REFILL = 3.0;
const float STABILITY_TOLERANCE = 1.5;

// Timing settings (milliseconds)
const unsigned long IR_DEBOUNCE = 300;
const unsigned long BUTTON_DEBOUNCE = 50;
const unsigned long STABLE_TIME = 1500;
const unsigned long SETTLE_TIME = 3000;
const unsigned long RETRY_TIME = 10000;

// Wi-Fi credentials
const char* WIFI_SSID = "Carlos iPhone";
const char* WIFI_PASSWORD = "hot spot";

// Hostinger API configuration
const char* API_URL =
    "https://darkseagreen-stinkbug-987347.hostingersite.com/pet-feeding/api/insert.php";

const char* API_KEY = "yYKaUptccamx5_-dgVkg7uCcK82vRuco_qFx2VYl-NY";

const char* FINGERPRINT =
    "6D:3F:4F:32:AC:EC:A8:BB:F4:D9:1F:CF:E9:F0:E5:64:DD:FA:81:E6";

HX711 scale;

U8G2_SSD1306_128X64_NONAME_F_HW_I2C display(
    U8G2_R0, U8X8_PIN_NONE
);

// Operating modes
enum State {
    IDLE,
    FEEDING,
    FEEDING_SETTLE,
    REFILL,
    REFILL_SETTLE
};

State state = IDLE;

// Weight measurements
float weight = 0;
float stableAnchor = 0;
float startWeight = 0;
float refillStartWeight = 0;

bool weightReady = false;

unsigned long stableSince = 0;
unsigned long lastWeightTime = 0;

// IR sensor and button variables
bool petPresent = false;
bool lastRawIR = false;

bool buttonPressed = false;
bool lastRawButton = false;

unsigned long irChangeTime = 0;
unsigned long buttonChangeTime = 0;

unsigned long feedingStart = 0;
unsigned long feedingEnd = 0;
unsigned long refillEnd = 0;

unsigned long lastDisplay = 0;
unsigned long lastRetry = 0;

// Save stable measurements before a button press
struct WeightSnapshot {
    float grams;
    unsigned long time;
    bool valid;
};

const int HISTORY_SIZE = 16;
WeightSnapshot history[HISTORY_SIZE] = {};

int historyIndex = 0;
unsigned long lastSnapshot = 0;

// Events waiting to be sent to Hostinger
struct Event {
    int duration;
    float grams;
    int code;
    String id;
};

const int QUEUE_SIZE = 8;
Event eventQueue[QUEUE_SIZE];

int queueHead = 0;
int queueCount = 0;

unsigned long eventCounter = 0;
String bootID;

bool queueOverflow = false;
bool attemptedUpload = false;

// ------------------------------------------------
// Load cell measurement and filtering
// ------------------------------------------------

void readWeight() {
    if (!scale.is_ready()) {
        return;
    }

    float rawWeight = scale.get_units(1);
    unsigned long now = millis();

    if (!weightReady) {
        weight = rawWeight;
        stableAnchor = rawWeight;
        stableSince = now;
        weightReady = true;
    } else {
        weight = 0.75 * weight + 0.25 * rawWeight;

        // Restart stability timer when weight changes
        if (fabs(rawWeight - stableAnchor)
                > STABILITY_TOLERANCE ||
            now - lastWeightTime > 500) {

            stableAnchor = rawWeight;
            stableSince = now;
        }
    }

    lastWeightTime = now;
}

bool freshWeight(unsigned long now) {
    return weightReady &&
           now - lastWeightTime < 500;
}

bool weightIsStable(unsigned long now) {
    return freshWeight(now) &&
           now - stableSince >= STABLE_TIME &&
           fabs(weight - stableAnchor)
               <= STABILITY_TOLERANCE;
}

// Save stable readings during normal monitoring
void saveStableWeight(unsigned long now) {
    if (!weightIsStable(now)) {
        return;
    }

    if (now - lastSnapshot < 250) {
        return;
    }

    lastSnapshot = now;

    history[historyIndex].grams = weight;
    history[historyIndex].time = now;
    history[historyIndex].valid = true;

    historyIndex = (historyIndex + 1) % HISTORY_SIZE;
}

// Retrieve the newest suitable measurement
bool getPreviousWeight(unsigned long now,
                       unsigned long minimumAge,
                       float &result) {

    bool found = false;
    unsigned long bestAge = 30001;

    for (int i = 0; i < HISTORY_SIZE; i++) {

        if (!history[i].valid) {
            continue;
        }

        unsigned long age = now - history[i].time;

        if (age >= minimumAge &&
            age <= 30000 &&
            age < bestAge) {

            result = history[i].grams;
            bestAge = age;
            found = true;
        }
    }

    return found;
}

void clearHistory() {
    for (int i = 0; i < HISTORY_SIZE; i++) {
        history[i].valid = false;
    }

    historyIndex = 0;
}

// ------------------------------------------------
// IR sensor and refill button
// ------------------------------------------------

void readIR(unsigned long now) {
    bool rawIR = digitalRead(IR_PIN) == LOW;

    if (rawIR != lastRawIR) {
        lastRawIR = rawIR;
        irChangeTime = now;
    }

    if (now - irChangeTime >= IR_DEBOUNCE) {
        petPresent = rawIR;
    }
}

bool readButton(unsigned long now) {
    bool rawButton = digitalRead(REFILL_PIN) == LOW;

    if (rawButton != lastRawButton) {
        lastRawButton = rawButton;
        buttonChangeTime = now;
    }

    if (now - buttonChangeTime >= BUTTON_DEBOUNCE) {

        if (rawButton != buttonPressed) {
            buttonPressed = rawButton;

            if (buttonPressed) {
                return true;
            }
        }
    }

    return false;
}

// ------------------------------------------------
// Event queue
// ------------------------------------------------

void queueEvent(int duration, float grams, int code) {

    if (queueCount >= QUEUE_SIZE) {
        queueOverflow = true;
        Serial.println("ERROR: Event queue is full.");
        Serial.println("New event was not saved.");
        return;
    }

    int index = (queueHead + queueCount) % QUEUE_SIZE;

    eventCounter++;

    eventQueue[index].duration = duration;
    eventQueue[index].grams = grams;
    eventQueue[index].code = code;

    eventQueue[index].id =
        "test10-" + String(ESP.getChipId(), HEX) +
        "-" + bootID +
        "-" + String(eventCounter);

    queueCount++;

    Serial.print("Event queued: ");
    Serial.println(eventQueue[index].id);

    Serial.print("Pending events: ");
    Serial.println(queueCount);
}

// ------------------------------------------------
// Feeding and refill event calculations
// ------------------------------------------------

void finishFeeding() {
    float consumed = startWeight - weight;

    float duration =
        (feedingEnd - feedingStart) / 1000.0;

    Serial.println();
    Serial.println("---------------------------");
    Serial.println("FEEDING SESSION COMPLETE");

    Serial.print("Initial weight: ");
    Serial.println(startWeight, 2);

    Serial.print("Final weight: ");
    Serial.println(weight, 2);

    Serial.print("Food consumed: ");
    Serial.print(consumed, 2);
    Serial.println(" g");

    Serial.print("Duration: ");
    Serial.print(duration, 2);
    Serial.println(" s");

    if (consumed >= MIN_CONSUMPTION &&
        duration >= 1.0) {

        Serial.println("Valid ATE event");

        queueEvent(
            (int)round(duration),
            consumed,
            1
        );

    } else {
        Serial.println("No valid feeding event");
    }

    Serial.println("---------------------------");

    state = IDLE;
    clearHistory();
}

void finishRefill() {
    float added = weight - refillStartWeight;

    Serial.println();
    Serial.println("---------------------------");
    Serial.println("REFILL COMPLETE");

    Serial.print("Initial weight: ");
    Serial.println(refillStartWeight, 2);

    Serial.print("Final food weight: ");
    Serial.println(weight, 2);

    Serial.print("Food added: ");
    Serial.print(added, 2);
    Serial.println(" g");

    if (added >= MIN_REFILL && weight >= 0) {

        Serial.println("Valid REFILL event");

        // Refill records contain total food weight
        queueEvent(-1, weight, -1);

    } else {
        Serial.println("No valid refill event");
    }

    Serial.println("---------------------------");

    state = IDLE;
    clearHistory();
}

// ------------------------------------------------
// Send queued events to Hostinger
// ------------------------------------------------

void sendQueuedEvent() {

    if (queueCount == 0 ||
        WiFi.status() != WL_CONNECTED) {
        return;
    }

    Event &event = eventQueue[queueHead];

    BearSSL::WiFiClientSecure client;
    client.setFingerprint(FINGERPRINT);

    HTTPClient https;

    if (!https.begin(client, API_URL)) {
        Serial.println("ERROR: HTTPS initialization failed.");
        return;
    }

    https.setTimeout(10000);

    https.addHeader("Content-Type", "application/json");
    https.addHeader("X-API-Key", API_KEY);
    https.addHeader("X-Event-ID", event.id);

    String payload =
        "{\"duration_s\":" + String(event.duration) +
        ",\"ATE_g\":" + String(event.grams, 2) +
        ",\"code\":" + String(event.code) + "}";

    Serial.println();
    Serial.println("Sending event to Hostinger...");

    Serial.print("Event ID: ");
    Serial.println(event.id);

    Serial.print("Payload: ");
    Serial.println(payload);

    int httpCode = https.POST(payload);

    Serial.print("HTTP response: ");
    Serial.println(httpCode);

    bool acknowledged = false;

    if (httpCode > 0) {
        String response = https.getString();

        Serial.print("Server response: ");
        Serial.println(response);

        acknowledged =
            (httpCode == 201 &&
             response.indexOf("\"stored\"") >= 0) ||

            (httpCode == 200 &&
             response.indexOf("\"duplicate\"") >= 0);

    } else {
        Serial.println(https.errorToString(httpCode));

        char sslError[128] = {};
        client.getLastSSLError(sslError, sizeof(sslError));
        Serial.println(sslError);
    }

    https.end();

    if (acknowledged) {

        // Remove event only after server acknowledgment
        eventQueue[queueHead].id = "";

        queueHead = (queueHead + 1) % QUEUE_SIZE;
        queueCount--;

        Serial.println("SUCCESS: Event acknowledged.");

    } else {
        Serial.println("Upload failed. Event retained for retry.");
    }

    Serial.print("Pending events: ");
    Serial.println(queueCount);
}

// ------------------------------------------------
// OLED display
// ------------------------------------------------

void updateDisplay() {

    const char* status;

    switch (state) {
        case FEEDING:
            status = "FEEDING";
            break;

        case FEEDING_SETTLE:
            status = "SETTLING";
            break;

        case REFILL:
            status = "REFILL MODE";
            break;

        case REFILL_SETTLE:
            status = "REFILL SETTLING";
            break;

        default:
            status = "MONITORING";
            break;
    }

    display.clearBuffer();

    display.setFont(u8g2_font_6x10_tr);
    display.drawStr(0, 10, "PET FEEDING SCALE");
    display.drawHLine(0, 15, 128);

    display.setFont(u8g2_font_ncenB14_tr);
    display.setCursor(0, 39);

    if (freshWeight(millis())) {
        display.print(fabs(weight) < 0.5 ? 0.0 : weight, 1);
        display.print(" g");
    } else {
        display.print("HX711 ERR");
    }

    display.setFont(u8g2_font_6x10_tr);
    display.drawStr(0, 51, status);

    display.setCursor(0, 63);

    if (state == REFILL) {
        display.print("Press to confirm");

    } else if (queueOverflow) {
        display.print("QUEUE FULL ERROR");

    } else {
        display.print(
            WiFi.status() == WL_CONNECTED ?
            "WiFi: OK" : "WiFi: OFF"
        );

        display.print(" Q:");
        display.print(queueCount);
    }

    display.sendBuffer();

    Serial.print("Weight: ");
    Serial.print(weight, 2);

    Serial.print(" g | IR: ");
    Serial.print(petPresent ? "Detected" : "Clear");

    Serial.print(" | ");
    Serial.print(status);

    Serial.print(" | Queue: ");
    Serial.println(queueCount);
}

// ------------------------------------------------
// Initial setup
// ------------------------------------------------

void setup() {

    Serial.begin(115200);

    pinMode(IR_PIN, INPUT);
    pinMode(REFILL_PIN, INPUT_PULLUP);

    Wire.begin(D2, D1);

    display.setI2CAddress(0x3C << 1);
    display.begin();

    display.clearBuffer();
    display.setFont(u8g2_font_6x10_tr);
    display.drawStr(0, 20, "Keep scale empty");
    display.drawStr(0, 40, "Calibrating...");
    display.sendBuffer();

    scale.begin(HX711_DOUT, HX711_SCK);

    if (!scale.wait_ready_timeout(2000)) {
        Serial.println("ERROR: HX711 not responding.");

        display.clearBuffer();
        display.drawStr(0, 30, "HX711 ERROR");
        display.sendBuffer();

        while (true) {
            delay(1000);
        }
    }

    scale.set_scale(CALIBRATION_FACTOR);

    delay(3000);
    scale.tare(10);

    Serial.println("Calibration complete.");

    // Connect to Wi-Fi without stopping sensor monitoring
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    // Generate a different event ID sequence for each boot
    bootID = String(ESP.random(), HEX) +
             "-" + String(ESP.random(), HEX);

    Serial.println();
    Serial.println("Smart Pet Feeding Monitor");
    Serial.println("Integrated system started.");
    Serial.println("Connecting to Wi-Fi...");
}

// ------------------------------------------------
// Main program loop
// ------------------------------------------------

void loop() {

    readWeight();

    unsigned long now = millis();

    readIR(now);

    bool newButtonPress = readButton(now);

    // Enter refill mode using weight recorded BEFORE
    // pressure was applied to the refill button.
    if (newButtonPress &&
        (state == IDLE ||
         state == FEEDING ||
         state == FEEDING_SETTLE)) {

        float previousWeight;

        if (getPreviousWeight(now, 1000, previousWeight)) {

            refillStartWeight = previousWeight;
            state = REFILL;

            Serial.println();
            Serial.println("REFILL MODE STARTED");

            Serial.print("Stable initial weight: ");
            Serial.print(refillStartWeight, 2);
            Serial.println(" g");

            Serial.println("Add food and press again.");

        } else {
            Serial.println("No stable baseline.");
            Serial.println("Clear sensor and let scale settle.");
        }

        // Do not treat the same press as confirmation
        newButtonPress = false;
    }

    switch (state) {

        case IDLE:

            // Record only stable, undisturbed weights
            if (!petPresent &&
                !lastRawIR &&
                !buttonPressed &&
                !lastRawButton) {

                saveStableWeight(now);
            }

            if (petPresent && !lastRawButton &&
                freshWeight(now)) {

                float previousWeight;

                if (getPreviousWeight(
                        now, 0, previousWeight)) {

                    startWeight = previousWeight;
                    feedingStart = now;
                    state = FEEDING;

                    Serial.println();
                    Serial.println("FEEDING STARTED");

                    Serial.print("Initial weight: ");
                    Serial.println(startWeight, 2);
                }
            }

            break;

        case FEEDING:

            if (!petPresent) {

                feedingEnd = now;
                state = FEEDING_SETTLE;

                Serial.println("Pet left. Waiting for stable weight.");
            }

            break;

        case FEEDING_SETTLE:

            if (petPresent) {
                state = FEEDING;

            } else if (!lastRawIR &&
                       now - feedingEnd >= SETTLE_TIME &&
                       weightIsStable(now)) {

                finishFeeding();
            }

            break;

        case REFILL:

            // Ignore IR feeding detection during refill
            if (newButtonPress) {

                refillEnd = now;
                state = REFILL_SETTLE;

                Serial.println("Refill confirmed.");
                Serial.println("Waiting for stable weight.");
            }

            break;

        case REFILL_SETTLE:

            // Wait until hands and button pressure are removed
            if (lastRawButton || buttonPressed ||
                lastRawIR || petPresent) {

                refillEnd = now;

            } else if (now - refillEnd >= SETTLE_TIME &&
                       weightIsStable(now)) {

                finishRefill();
            }

            break;
    }

    // Update OLED and Serial Monitor
    if (now - lastDisplay >= 500) {
        lastDisplay = now;
        updateDisplay();
    }

    // Upload only during idle monitoring
    if (state == IDLE &&
        !petPresent &&
        !lastRawIR &&
        !lastRawButton &&
        !buttonPressed &&
        weightIsStable(now) &&
        queueCount > 0 &&
        WiFi.status() == WL_CONNECTED &&
        (!attemptedUpload ||
         now - lastRetry >= RETRY_TIME)) {

        attemptedUpload = true;

        sendQueuedEvent();

        lastRetry = millis();

        // Require fresh measurements after HTTPS transmission
        stableSince = millis();

        if (queueCount == 0) {
            attemptedUpload = false;
        }
    }

    delay(10);
}
