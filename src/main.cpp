#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <ElegantOTA.h>
#include <LittleFS.h>
#include <PID_v1.h>
#include <WiFi.h>
#include <freertos/semphr.h>

#include "MAX6675.h"  // Rob Tillaart's library
#include "secrets.h"

// --- Pin assignments (ESP32-C3) ---
#define MAXSO 4     // MISO / DO (Data Out)
#define MAXCLK 5    // SCK / Clock
#define MAXCS 3     // Chip Select
#define SSR_PIN 10  // SSR control (kept off during tests)

// --- Tunables ---
const unsigned long SERIAL_WAIT_MS = 3000;   // Max time to wait for USB CDC
const unsigned long WIFI_TIMEOUT_MS = 20000; // Max time to wait for WiFi
const size_t MAX_HISTORY_POINTS = 3600;      // ~1 h of history at 1 sample/s

// Create the sensor object without arguments
MAX6675 thermocouple(MAXCS, MAXSO, MAXCLK);
AsyncWebServer server(80);

struct Point {
  long time;
  float temp;
};
std::vector<Point> profile = {{0, 25},       {40000, 115},  {160000, 200},
                              {170000, 217}, {200000, 250}, {220000, 250},
                              {270000, 217}, {360000, 25}};
std::vector<Point> history;

bool isRunning = false;
unsigned long startTime = 0;

// Guards profile/history/Input/Setpoint/Output/isRunning, which are accessed
// both from the async web task and from loop() (the Arduino task).
SemaphoreHandle_t stateMutex = nullptr;

// --- PID variables ---
double Setpoint, Input, Output;
// Initial values: Kp (proportional gain), Ki (integral), Kd (derivative)
double Kp = 30.0, Ki = 8.0, Kd = 35.0;
PID myPID(&Input, &Output, &Setpoint, Kp, Ki, Kd, DIRECT);

int WindowSize = 250;
unsigned long windowStartTime;

float getSetpoint(unsigned long elapsed) {
  if (!isRunning) return 25.0;
  for (size_t i = 0; i < profile.size() - 1; i++) {
    if (elapsed >= profile[i].time && elapsed < profile[i + 1].time) {
      float span = profile[i + 1].time - profile[i].time;
      float progress = (elapsed - profile[i].time) / span;
      return profile[i].temp +
             (profile[i + 1].temp - profile[i].temp) * progress;
    }
  }
  return 25.0;
}

const float Temp_L = 25.0;
const float Temp_H = 250.0;

const double Kp_L = 15.0, Ki_L = 2.0, Kd_L = 40.0;

const double Kp_H = 45.0, Ki_H = 10.0, Kd_H = 15.0;

double getKp(float temp) {
  if (temp <= Temp_L) return Kp_L;
  if (temp >= Temp_H) return Kp_H;
  // Linear scaling: y = y1 + (x - x1) * (y2 - y1) / (x2 - x1)
  return Kp_L + (temp - Temp_L) * (Kp_H - Kp_L) / (Temp_H - Temp_L);
}

double getKi(float temp) {
  if (temp <= Temp_L) return Ki_L;
  if (temp >= Temp_H) return Ki_H;
  return Ki_L + (temp - Temp_L) * (Ki_H - Ki_L) / (Temp_H - Temp_L);
}

double getKd(float temp) {
  if (temp <= Temp_L) return Kd_L;
  if (temp >= Temp_H) return Kd_H;
  return Kd_L + (temp - Temp_L) * (Kd_H - Kd_L) / (Temp_H - Temp_L);
}

void setup() {
  stateMutex = xSemaphoreCreateMutex();

  // Initialize the serial port and wait briefly for USB CDC to enumerate
  Serial.begin(115200);
  unsigned long serialStart = millis();
  while (!Serial && millis() - serialStart < SERIAL_WAIT_MS) delay(10);

  Serial.println("--- MAX6675 Temperature Test Starting ---");

  // Keep the SSR off for safety
  pinMode(SSR_PIN, OUTPUT);
  digitalWrite(SSR_PIN, LOW);

  SPI.begin();
  thermocouple.begin();
  Serial.println("Sensor initialized. Reading data...");

  if (!LittleFS.begin()) {
    Serial.println("LittleFS error!");
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  unsigned long wifiStart = millis();
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED &&
         millis() - wifiStart < WIFI_TIMEOUT_MS) {
    delay(500);
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\nWiFi connected: %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("\nWiFi connection failed, continuing offline");
  }

  windowStartTime = millis();

  myPID.SetOutputLimits(0, WindowSize);
  myPID.SetMode(AUTOMATIC);

  server.on("/", HTTP_GET, [](AsyncWebServerRequest* request) {
    request->send(LittleFS, "/index.html", "text/html");
  });

  // Vendored chart library and its stylesheet
  server.on("/uPlot.iife.min.js", HTTP_GET,
            [](AsyncWebServerRequest* request) {
              request->send(LittleFS, "/uPlot.iife.min.js",
                            "application/javascript");
            });
  server.on("/uPlot.min.css", HTTP_GET, [](AsyncWebServerRequest* request) {
    request->send(LittleFS, "/uPlot.min.css", "text/css");
  });

  server.on("/data", HTTP_GET, [](AsyncWebServerRequest* request) {
    float temp, setpoint, output;
    bool running;
    std::vector<Point> profileCopy, historyCopy;

    // Snapshot shared state under lock, then build the response unlocked
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    temp = Input;
    setpoint = Setpoint;
    output = Output;
    running = isRunning;
    profileCopy = profile;
    int startIdx = history.size() > 300 ? history.size() - 300 : 0;
    historyCopy.assign(history.begin() + startIdx, history.end());
    xSemaphoreGive(stateMutex);

    JsonDocument doc;
    doc["temp"] = temp;
    doc["setpoint"] = setpoint;
    doc["output"] = output;
    doc["running"] = running;
    doc["kp"] = getKp(temp);
    doc["ki"] = getKi(temp);
    doc["kd"] = getKd(temp);

    JsonArray profArr = doc["profile"].to<JsonArray>();
    for (auto p : profileCopy) {
      JsonArray pt = profArr.add<JsonArray>();
      pt.add(p.time);
      pt.add(p.temp);
    }

    JsonArray h = doc["history"].to<JsonArray>();
    for (auto p : historyCopy) {
      JsonArray pt = h.add<JsonArray>();
      pt.add(p.time);
      pt.add(p.temp);
    }

    String response;
    serializeJson(doc, response);
    request->send(200, "application/json", response);
  });

  server.on("/start", HTTP_GET, [](AsyncWebServerRequest* request) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    isRunning = true;
    startTime = millis();
    history.clear();
    xSemaphoreGive(stateMutex);
    request->send(200);
  });

  server.on("/stop", HTTP_GET, [](AsyncWebServerRequest* request) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    isRunning = false;
    Output = 0;
    xSemaphoreGive(stateMutex);
    request->send(200);
  });

  server.on(
      "/setcurve", HTTP_POST, [](AsyncWebServerRequest* request) {}, NULL,
      [](AsyncWebServerRequest* request, uint8_t* data, size_t len,
         size_t index, size_t total) {
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, data, len);
        if (err) {
          request->send(400, "application/json",
                        "{\"error\":\"Invalid JSON\"}");
          return;
        }
        if (!doc.is<JsonArray>()) {
          request->send(400, "application/json",
                        "{\"error\":\"Expected array\"}");
          return;
        }
        std::vector<Point> newProfile;
        for (JsonVariant v : doc.as<JsonArray>()) {
          if (!v.is<JsonArray>() || v.size() != 2) continue;
          long t = v[0].as<long>();
          float temp = v[1].as<float>();
          newProfile.push_back({t, temp});
        }
        if (newProfile.size() < 2) {
          request->send(400, "application/json",
                        "{\"error\":\"Too few points\"}");
          return;
        }
        xSemaphoreTake(stateMutex, portMAX_DELAY);
        profile = newProfile;
        xSemaphoreGive(stateMutex);
        request->send(200, "application/json", "{\"ok\":true}");
      });

  ElegantOTA.begin(&server);

  ElegantOTA.onStart([]() { Serial.println("OTA update started..."); });
  ElegantOTA.onEnd([](bool success) {
    Serial.printf("OTA finished: %s\n", success ? "DONE" : "ERROR");
  });

  server.begin();
}

void loop() {
  ElegantOTA.loop();
  static unsigned long lastRead = 0;

  if (millis() - lastRead > 250) {
    lastRead = millis();
    thermocouple.read();
    float t = thermocouple.getCelsius();

    float logTemp, logSetpoint, logOutput;
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    if (!isnan(t) && t > 0) Input = t;

    myPID.SetTunings(getKp(Input), getKi(Input), getKd(Input));

    if (isRunning) {
      Setpoint = getSetpoint(millis() - startTime);
      myPID.Compute();
    }
    logTemp = Input;
    logSetpoint = Setpoint;
    logOutput = Output;
    xSemaphoreGive(stateMutex);

    Serial.printf("Temperature: %.2f °C, Setpoint: %.2f °C, Output: %.2f\n",
                  logTemp, logSetpoint, logOutput);
  }

  static unsigned long lastHistorySave = 0;
  if (millis() - lastHistorySave > 1000) {
    lastHistorySave = millis();
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    if (isRunning) {
      history.push_back({(long)(millis() - startTime), (float)Input});
      if (history.size() > MAX_HISTORY_POINTS) {
        history.erase(history.begin(),
                      history.begin() + (history.size() - MAX_HISTORY_POINTS));
      }
    }
    xSemaphoreGive(stateMutex);
  }

  unsigned long now = millis();
  if (now - windowStartTime > WindowSize) windowStartTime += WindowSize;

  bool active;
  double out;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  active = isRunning;
  out = Output;
  xSemaphoreGive(stateMutex);

  digitalWrite(SSR_PIN, (active && out > (now - windowStartTime)) ? HIGH : LOW);
}
