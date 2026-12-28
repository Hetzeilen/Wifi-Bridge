/*
 * PROJECT: ESP32-C3 SuperMini Ultimate WiFi-UART Bridge
 * FUNCTIES: 
 * - USB-C naar UART1 (GPIO 20/21) Bridge: UART1 want Serial is USB-CDC, de bridge werkt voor Serial1
 * - Web Interface met AJAX Live Log (geen refresh nodig)
 * - Auto-scrolling monitor box
 * - LittleFS Flash opslag voor WiFi & mDNS settings
 * - SAFE MODE: Houd BOOT-knop ingedrukt bij opstarten voor nood-AP (192.168.4.1)
 * 
 *  Latere uitbreiding:
 * DS3231 SQW  →  ESP32‑C3 GPIO (any interrupt‑capable pin)
 * GND         →  GND
 */


#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <LittleFS.h>
#include <ESPmDNS.h>
#include <iostream>
#include <map>
#include <memory>
#include <vector>
#include <string>
#include <utility>
#include <cstring>

//#include <print>
#include <fmt.h>
#include <Wire.h>
#include <RTClib.h>
#include <Bme280.h>
#include "station_selectors.h"  // the dependenct struct InputOptions is also used in other variables but stationSelectors

const char*  clockFaces[] PROGMEM = {
  "\xF0\x9F\x95\x9B", // 12:00
  "\xF0\x9F\x95\xA7", // 12:30
  "\xF0\x9F\x95\x90", // 1:00
  "\xF0\x9F\x95\x9C", // 1:30
  "\xF0\x9F\x95\x91", // 2:00
  "\xF0\x9F\x95\x9D", // 2:30
  "\xF0\x9F\x95\x92", // 3:00
  "\xF0\x9F\x95\x9E", // 3:30
  "\xF0\x9F\x95\x93", // 4:00
  "\xF0\x9F\x95\x9F", // 4:30
  "\xF0\x9F\x95\x94", // 5:00
  "\xF0\x9F\x95\xA0", // 5:30
  "\xF0\x9F\x95\x95", // 6:00
  "\xF0\x9F\x95\xA1", // 6:30
  "\xF0\x9F\x95\x96", // 7:00
  "\xF0\x9F\x95\xA2", // 7:30
  "\xF0\x9F\x95\x97", // 8:00
  "\xF0\x9F\x95\xA3", // 8:30
  "\xF0\x9F\x95\x98", // 9:00
  "\xF0\x9F\x95\xA4", // 9:30
  "\xF0\x9F\x95\x99", // 10:00
  "\xF0\x9F\x95\xA5", // 10:30
  "\xF0\x9F\x95\x9A", // 11:00
  "\xF0\x9F\x95\xA6"  // 11:30
};

struct tm timeInfo;
typedef uint8_t UInt8;

// --- HARDWARE PIN DEFINITIES ---
#define BOOT_BUTTON_PIN 9   // De fysieke BOOT knop op de C3 SuperMini
#define UART1_RX 6          // Standaard RX pin voor externe hardware
#define UART1_TX 7          // Standaard TX pin voor externe hardware
#define SDA 10              // I2C SDA pin voor RTC
#define SCL 1               // I2C SCL pin voor RTC
#define RTC_DS3231_ADDRESS 0x68 // I2C adres van de DS3231 RTC
#define BME_280_ADDRESS 0x76 // I2C adres van de BME280 sensor
#define SEALEVELPRESSURE_HPA (1013.25) // Standaard zeeniveau druk voor BME280

// --- Hulpstructuren voor HTML formatting
enum UiCommandType : uint8_t {
  UI_COMMAND_RECEIVE = 1,
  UI_COMMAND_WRITE = 2,
  UI_COMMAND_FILTER = 3,
  UI_COMMAND_GETTIME = 4,
  UI_COMMAND_RESTART = 9
};
constexpr size_t MAX_WS_JSON = 16384;  // 16Kb
struct UiCommand {
  UiCommandType type;
  uint32_t clientId;
  uint32_t requestId;
  char payload[64];
  char window[24];
  char status[24];
};

UiCommand loopCmd{};
StaticJsonDocument<384> wsJsonDoc;
StaticJsonDocument<MAX_WS_JSON> wsSendJsonDoc;
char wsSendJsonBuffer[MAX_WS_JSON];
// mutex semaforen om stringmanipulatie te beschermen
// semafoor voor wsJsonDoc

SemaphoreHandle_t wsJsonDocMutex = NULL;
SemaphoreHandle_t wsSendJsonMutex = NULL;

// semafoor voor htmlFilterConfig
SemaphoreHandle_t htmlFilterConfigMutex = NULL;

// semafoor voor htmlNavtexMessageListContainer
SemaphoreHandle_t htmlNavtexMessageListMutex = NULL;

// semafoor voor eventLog
SemaphoreHandle_t eventLogMutex = NULL;

QueueHandle_t uiCommandQueue; // replace FMSState with a queue to handle UI commands

// =========================
// HASH FUNCTION (FNV-1a)
// =========================

uint32_t fnv1aHash(const std::string& s) {
    uint32_t hash = 0x811C9DC5;
    for (size_t i = 0; i < s.length(); i++) {
        hash ^= (uint8_t)s[i];
        hash *= 0x01000193;
    }
    return hash;
};
// =========================
// NAVTEX MESSAGE STRUCTURE
// =========================

struct NavtexMessage {
  std::string raw;               // full NAVTEX message text block (for this station)
  std::string messageKey;        // EA99, GA47, TD42, ...
  bool markedForDeletion = false;    // checkbox flag. When true expand, otherwise collapse
  NavtexMessage* next = nullptr;

  NavtexMessage(const std::string& message, const std::string& key)
    : raw(message), messageKey(key), markedForDeletion(false), next(nullptr) {}
};


// --- CONFIGURATIE STRUCTUUR ---
struct Config {
  String version = "v3";
  String ssid = "navtex";
  String pass = "navtex78";
  String mdns = "navtex";
  long baud = 38400;
  String parity = "N"; // N=none, E=even, O=odd
  String stopBits = "1"; // 1, 1.5, 2
  String dataBits = "8"; // 5, 6, 7, 8
  String hasRTC = "0"; // "0" = geen RTC, "1" = RTC aanwezig
  String hasBME = "0"; // "0" = geen BMP280, "1" = BMP280 aanwezig
  String stationCodeToFilter = "T"; // Default to Oostende Radio
  String subjectIndicatorToFilter = "A"; // Default to Navigational Warnings
} myCfg;

std::vector<InputOption> stopBitOptions = {
  {"opt1", "1", "1", false},
  {"opt2", "1.5", "1.5", false},
  {"opt3", "2", "2", false}
};

std::vector<InputOption> dataBitOptions = {
  {"opt1", "5", "5", false},
  {"opt2", "6", "6", false},
  {"opt3", "7", "7", false},
  {"opt4", "8", "8", false}
};

std::vector<InputOption> parityOptions = {
  {"opt1", "N", "No Parity", false},
  {"opt2", "E", "Even", false},
  {"opt3", "O", "Odd",   false}
};

// Hier komen de Navtex Subject Indicator Characters
std::vector<InputOption> subjectIndicators = {
  {"opt1", "A", "[A] Navigational Warnings", false},
  {"opt2", "B", "[B] Meteorological Warnings", false},
  {"opt3", "C", "[C] Ice Reports", false},
  {"opt4", "D", "[D] Search & Rescue Information, and pirate attack warnings", false},
  {"opt5", "E", "[E] Meteorological Forecasts", false},
  {"opt6", "F", "[F] Pilot service Messages", false},
  {"opt7", "G", "[G] DECCA Messages", false},
  {"opt8", "H", "[H] LORAN Messages", false},
  {"opt9", "J", "[J] SATNAV Messages", false},
  {"opt10","K", "[K] Other Electronic Navaid Messages", false},
  {"opt11","L", "[L] Navigational warnings additional to letter A", false},
  {"opt12","V", "[V] Special Services Allocated by NAVTEX Panel (V)", false},
  {"opt13","W", "[W] Special Services Allocated by NAVTEX Panel (W)", false},
  {"opt14","X", "[X] Special Services Allocated by NAVTEX Panel (X)", false},
  {"opt15","Y", "[Y] Special Services Allocated by NAVTEX Panel (Y)", false},
  {"opt16","Z", "[Z] No messages on hand.", false} 
};
// We definiëren een globale debug variabele om de navtex tekst slechts 1 keer te lezen
bool runOnce = true;

// We hergebruiken de BOOT knop voor andere functionaliteiten met korte druk
unsigned long buttonPressedTime = 0;
unsigned long functionEnteredTime = 0;
const long LONG_PRESS_TIME = 3000; // 3 seconden voor lange druk
bool isPressing = false;
int buttonState = 0;
String serial1In = ""; // From Serial1

const char* CFG_PATH = "/config.txt";
uint8_t configuration_UART =  0x06; // SERIAL_8N1
uint8_t bit_parite;
uint8_t bit_arret;
uint8_t longueur_donnees;
// Provide RealTime Clock DS3231 support via I2C
RTC_DS3231 rtc;
Bme280TwoWire bme;
AsyncWebServer server(80);
AsyncWebSocket ws("/ws"); // Handle webSockets for asynchronous updates

String eventLog = ""; // Reserveer geheugen voor logboek, voorkomt fragmentatie
const int maxLogLines = 25;
const unsigned long LOG_PUSH_INTERVAL_MS = 250;
bool logUpdatePending = false;
unsigned long lastLogPushMs = 0;
bool safeModeActive = false;
bool signalHardwareChange = false; // Variabele om aan te geven dat er nieuwe hardware is gedetecteerd, kan later worden gebruikt voor notificaties

std::string parityRadioOptions; // Globale variabele om de gegenereerde Parity Radio HTML op te slaan
std::string stopBitRadioOptions; // Globale variabele om de gegenereerde Stop Bit Dropdown HTML op te slaan
std::string dataBitRadioOptions; // Globale variabele om de gegenereerde Data Bit Dropdown HTML op te slaan

std::string globalWallClock; // Elke keer dat we CastWallClock() gebruiken vangen we dat opzicht op

unsigned long timeWallClockCasted = 0; // We remmen het tonen van de muurklok af (vanuit loop)
const unsigned long CLOCK_PUSH_INTERVAL_MS = 60000; // Push wall clock update every 60 seconds
unsigned long timeBMERead = 0; // We remmen het lezen van de BME280 af (vanuit loop)
const unsigned long BME_READ_INTERVAL_MS = 300000; // Push wall clock update every 5 minutes
String htmlHeaderString PROGMEM = "<!DOCTYPE html><html lang=nl><head><title>Navtex Bridge</title><link rel='icon' type='image/x-icon' href='/favicon.ico'><meta name='viewport' charset='UTF-8' content='width=device-width, initial-scale=1'>";; // Globale variabele om de HTML header op te slaan
String htmlCSS PROGMEM = R"rawliteral(
  <style>
body {
  font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', 'Roboto', 'Helvetica', 'Arial', sans-serif;
  background: #f4f7f6; 
  padding: 15px;
}

.container {
  display: flex;
  flex-wrap: wrap;
  gap: 20px;
  max-width: 1200px;
  margin: 0 auto;
  padding: 20px;
}
.card {
  background: #fff;
  padding: 15px;
  border-radius: 10px;
  box-shadow: 0 2px 5px rgba(0,0,0,0.1);
  margin-bottom: 15px;
}
.secDiv input {
  width: 48%;
  display: inline-block;
}
.secDiv input:first-child {
  margin-right: 4%;
}
.box {
  flex: 1 1 300px;
  background: #f4f4f4;
  border: 1px solid #ccc;
  padding: 20px;
  border-radius: 8px;
}
input[type=text], input[type=password] {
  width: 100%;
  padding: 10px;
  margin: 5px 0;
  box-sizing: border-box;
}
.btn {
  padding: 10px 20px;
  background: #007bff;
  color: #fff;
  border: none;
  border-radius: 5px;
  cursor: pointer;
  width: 40%;
}
button:disabled {
  cursor: not-allowed;
}
#msgList {
  display: inline-flex;
  align-items: center;
  gap: 8px;
}
#msgList.loading::before {
  content: "";
  width: 16px;
  height: 16px;
  border: 2px solid #e0e0e0;
  border-top-color: #007bff;
  border-radius: 50%;
  animation: spin 0.8s linear infinite;
  pointer-events: none;
}
@keyframes spin {
  to { transform: rotate(360deg); }
}
.custom-check {
  display: none;
}

/* Standaard stijl van de 'knop' (het label) */
.knop-stijl {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 10px 20px;
  background-color: #f0f0f0;
  border: 2px solid #ccc;
  cursor: pointer;
  border-radius: 5px;
  transition: all 0.3s;
}

/* Symbool voor de checkbox (unchecked) */
.status-icon::before {
  content: "☐";
  margin-right: 8px;
}

/* Het element dat we willen verbergen */
.content {
  display: none;
  margin-top: 20px;
  padding: 15px;
  background-color: #e7f3fe;
  border-left: 6px solid #2196F3;
}

/* DE MAGIE: Als de checkbox GECHECKED is */
.custom-check:checked + .knop-stijl {
  background-color: #4CAF50;
  color: white;
  border-color: #388E3C;
}

.custom-check:checked + .knop-stijl .status-icon::before {
  content: "☑";
}

.custom-check:checked ~ .content {
  display: block;
}

.tabular-list {
  list-style: none;
  padding: 0;
  margin: 0;
  border: 1px solid #ddd; /*outer border around whole list */
  border-radius: 4px; /* Optional: slightly rounded corners */
  overflow: hidden; /* Ensures row backgrounds respect rounded corners */
}

.tabular-list li {
  padding: 10px 14px;
  border-bottom: 1px solid #ddd; /* inner row separator */
  background-color: #ffffff; /* default background */
}

.tabular-list li:last-child {
  border-bottom: none; /* Remove border for the last item */
}

.tabular-list li:nth-child(even) {
  background-color: #f8f9fa; /* alternate row background */
}

.tabular-list li:hover {
  background-color: #f1f3f5 /* hover effect */
}
</style>
</head><body>
  )rawliteral";  // Globale variabele om de CSS op te slaan
String htmlSafeModeHeader; // Globale variabele om de Safe Mode header op te slaan
String htmlWifiConfig;   // Globale variabele om het WiFi Config formulier op te slaan
String htmlDeviceHeader;   // Globale variabele om de WiFi Config HTML op te slaan
String htmlUartSend PROGMEM = R"rawliteral(
<div class='container'><div class='box'>
  <h3>📤 UART Command</h3>
  <!-- Toggle: UART Command -->
  <input type="checkbox" id="uartToggle" class="custom-check">
  <label for="uartToggle" class="knop-stijl">
    <span class="status-icon"></span>
    Toon UART opties
  </label>
  <div class="content"><p>Command:</p>
    <label><input type='text' name='commandText' id='command' placeholder='Typ bericht naar hardware...' maxlength="64"></label>
    <button onclick='requestSynched("write", "writeResult", "command", this)'>Verzenden</button>
    <div id='Antwoord' class='box'>Antwoord: <span id='writeResult'>{}</span><br></div>
  </div>
</div>
)rawliteral"; // Globale variabele om de UART Send HTML op te slaan

String htmlLog PROGMEM = R"rawliteral(
<div class='box'>
  <h3>📟 Seriële Monitor</h3><br><button onclick="clearLog()">Clear Log</button>
  <div id='logArea' class='box'>)rawliteral" + eventLog + R"rawliteral(</div>
</div>
</body></html>
)rawliteral"; // Globale variabele om de Log HTML op te slaan
String htmlJavascriptFunction PROGMEM = R"rawliteral(
<script>
// clockFaces
const clockFaces = [
  "\u{1F55B}", "\u{1F567}", // 12:00, 12:30
  "\u{1F550}", "\u{1F55C}", // 1:00, 1:30
  "\u{1F551}", "\u{1F55D}", // 2:00, 2:30
  "\u{1F552}", "\u{1F55E}", // 3:00, 3:30
  "\u{1F553}", "\u{1F55F}", // 4:00, 4:30
  "\u{1F554}", "\u{1F560}", // 5:00, 5:30
  "\u{1F555}", "\u{1F561}", // 6:00, 6:30
  "\u{1F556}", "\u{1F562}", // 7:00, 7:30
  "\u{1F557}", "\u{1F563}", // 8:00, 8:30
  "\u{1F558}", "\u{1F564}", // 9:00, 9:30
  "\u{1F559}", "\u{1F565}", // 10:00, 10:30
  "\u{1F55A}", "\u{1F566}"  // 11:00, 11:30
];
let timeOffset = 0;
let clockRefreshInterval = null;
function receiveHostTime(hostTimeMs) {
  hostTimeMs = Number(hostTimeMs);
  if (!Number.isFinite(hostTimeMs)) {
    console.error("Invalid host time:", hostTimeMs);
    return;
  }
  timeOffset = hostTimeMs - Date.now();
  if (!clockRefreshInterval) {
    startLocalClock();
  }
}
function startLocalClock() {
  function updateClock() {
    const synchronizedTime = new Date(Date.now() + timeOffset);
    const hour = synchronizedTime.getHours();
    const minute = synchronizedTime.getMinutes();
    const index = (hour % 12) * 2 + (minute >= 30 ? 1 : 0);
    const timeString = synchronizedTime.toLocaleTimeString("nl-BE", {
      hour: "2-digit",
      minute: "2-digit",
      second: "2-digit",
      hour12: false
    });
    const clock = document.getElementById("clockFace");
    if (clock) {
      clock.textContent = `${clockFaces[index]} ${timeString}`;
    }
  }
  updateClock();
  clockRefreshInterval = window.setInterval(updateClock, 1000);
}
// Intentionally close socket when leaving page, like for /getclock or /device
window.addEventListener("pagehide", () => {
    if (socket) {
        socket.close(1000, "Leaving page");
    }
});
let socket; // Declare socket in a broader scope to allow reconnection
let reconnectTimer = null;
let nextRequestId = 1;
const pendingRequests = new Map();
const handlers = {logArea: addToLogHandler, clockFace: updateElementHandler, filterFace: updateElementHandler, msgList: updateElementHandler, writeResult: updateElementHandler, measureHistory: measureHistoryHandler};
function connectWebSocket() {
  if (socket) {
    try {
      socket.close();
    } catch (err) {}
  }
  const protocol = (location.protocol === 'https:') ? 'wss' : 'ws';
  socket = new WebSocket(protocol + '://' + location.host + '/ws');
  socket.onopen = async () => {
    console.log("WebSocket connected");
    try {
      const hostTimeMs = await sendSynchedRequest("gettime", "");
      receiveHostTime(hostTimeMs); // Converts the payload to Number internally
    } catch (err) {
      console.error("Could not sync clock:", err);
    }
  }
  socket.onmessage = (event) => {
    let msg;
    try {
      msg = JSON.parse(event.data);
    } catch (err) {
      console.error("Invalid JSON:", event.data);
      return;
    }
    console.log(JSON.stringify(msg, null, 2));
    if (!msg.window || typeof msg.payload === "undefined") {
      console.error("Invalid message format:", event.data);
      return;
    }

    if (msg.requestId != undefined) {
      // This line implicitely reads and assigns from map, equivalent to
      // const { resolve } = pendingRequests.get(msg.requestId)
      const pending = pendingRequests.get(msg.requestId);

      if (!pending) {
        console.warn("No pending request for response:", msg.requestId);
        return;
      }
      if (pending.timeoutId) {
        clearTimeout(pending.timeoutId);
      }
      pendingRequests.delete(msg.requestId);
      if (msg.status && msg.status === "error") {
        pending.reject(new Error(msg.payload));
        return;
      }
      pending.resolve(msg.payload);
      return;
    }
    // Unsolicited server update
    const handler = handlers[msg.window];
    if (!handler) {
      console.error("No handler for window:", msg.window);
      return;
    }
    handler(msg.payload, msg.window);
  }
  socket.onerror = () => console.log('WebSocket error');
  socket.onclose = (event) => {
    console.log("WebSocket closed", event.code, event.reason);
    for (const [id, pending] of pendingRequests) {
      pending.reject(new Error("Connection lost"));
    }
    pendingRequests.clear();
    if (!reconnectTimer) {
      reconnectTimer = setTimeout(() => {
        reconnectTimer = null;
        connectWebSocket();
      }, 2000);
    }
  }
}
// End of WebSocket connection setup
function addToLogHandler(msg, window) {
  let element;
  element = document.getElementById(window);
  if (!element) return;
  element.innerHTML = msg;
  const isNearBottom = element.scrollHeight - element.clientHeight <= element.scrollTop + 50;
  if (isNearBottom) element.scrollTop = element.scrollHeight;
}
function updateElementHandler(thismsg, kind) {
  let element;
  const elementId = {
    clockFace: 'clockFace',
    filterFace: 'filterFace',
    msgList: 'msgList',
    writeResult: 'writeResult'
  }[kind];

  if (!elementId) return;
  element = document.getElementById(elementId);
  if (!element) return;
  element.innerHTML = thismsg;
}
function clearLog() {
    document
            .getElementById("logArea")
            .innerHTML = "";
}
async function requestFilterSynched(event) {
  event.preventDefault();
  const form = event.target;
  // Request for new filterSettings but await the result
  // otherwise payload will be the element value
  const station = form.elements["stationSelector_group"].value;
  const subject = form.elements["subjectIndicator_group"].value;
  const msgList = document.getElementById("msgList");
  if (!station || !subject) {
    console.log("No station or subject selected");
    msgList.textContent = "Selecteer station en onderwerp.";
    return;
  }
  try {
    // Wait here upon esp32 response
    msgList.textContent = "Wacht op antwoord...";
    const result = await sendSynchedRequest("filter", `${station}|${subject}`);
    msgList.innerHTML = result;
  } catch (err) { // Pas de HTML aan bij een fout of timeout
    msgList.textContent = "Fout na verzenden.";
    console.error("Error waiting, ", err.message);
  }
}            
async function requestSynched(command, msgElementId, payloadId, button) {
  // When no payload is required then payloadId is passed as undefined
  // otherwise payload will be the element value
  let payload;
  if (payloadId !== undefined) {
    const input = document.getElementById(payloadId);
    if (!input) {
      console.error(`Element '${payloadId}' not found`);
      return;
    }
    payload = input.value.trim();
  } else { payload = ""; }
  const msgField = msgElementId !== undefined
    ? document.getElementById(msgElementId)
    : null;
  if (button) button.disabled = true;
  if (msgField) msgField.classList.add("loading");
  try {
    // Wait here upon esp32 response
    const result = await sendSynchedRequest(command, payload);
    if (msgElementId !== undefined) {
      if (!msgField) {
        console.error(`Element '${msgElementId} not found`);
        return;
      }
      msgField.innerHTML = result;
    }
  } catch (err) { // Pas de HTML aan bij een fout of timeout
    console.error("Error waiting, ", err.message);
    console.error(err);
    console.error(err.stack);
  } finally {
    if (msgField) msgField.classList.remove("loading");
    if (button) button.disabled = false;
  }
}
function sendSynchedRequest(cmd, payload) {
  return new Promise((resolve, reject) => {
    if (!socket || socket.readyState !== WebSocket.OPEN) {
      reject(new Error("WebSocket is not connected"));
      return;
    }
    const requestId = nextRequestId++;
    console.log("CREATE REQUEST ", requestId);
    const timeoutId = setTimeout(() => {
      console.log("TIMEOUT CHECK ", requestId, " pending: ", pendingRequests.has(requestId));
      if (pendingRequests.has(requestId)) {
        console.log("TIMEOUT", requestId);
        pendingRequests.delete(requestId);
        reject(new Error("Command timed out"));
      }
    }, 300000);
    pendingRequests.set(requestId, { resolve, reject, timeoutId });
    socket.send(JSON.stringify({
      command: cmd,
      requestId: requestId,
      payload: payload
    }));
  });
}
function sendUartCommand(event) {
  if (!socket || socket.readyState !== WebSocket.OPEN) {
    console.error("WebSocket is not connected");
    return;
  }
  const command = document.getElementById("command").value.trim();
  if (!command) return;
  socket.send(JSON.stringify({
    command: "write",
    payload: command
  }));

  document.getElementById("command").value = "";
}
function measureHistoryHandler(values) {
  const container = document.getElementById('measureHistory');
  if (!container) return;

  if (!Array.isArray(values) ||
      values.length !== 16 ||
      !values.every(Number.isFinite)) {
    console.error('Expected 16 numeric readings:', values);
    return;
  }

  const width = 640;
  const height = 240;
  const pad = { top: 24, right: 16, bottom: 34, left: 48 };

  const min = Math.min(...values);
  const max = Math.max(...values);
  const extra = (max - min) * 0.1 || 1;
  const low = min - extra;
  const high = max + extra;

  const x = i => pad.left + i * (width - pad.left - pad.right) / 15;
  const y = value =>
    pad.top + (high - value) * (height - pad.top - pad.bottom) / (high - low);

  const readings = values.map((value, i) => `${x(i)},${y(value)}`).join(' ');

  container.innerHTML = `
    <svg viewBox="0 0 ${width} ${height}" role="img"
         aria-label="16 readings with overall minimum and maximum"
         style="width:100%;height:auto">
      <line x1="${pad.left}" y1="${y(min)}"
            x2="${width - pad.right}" y2="${y(min)}"
            stroke="#1f77b4" stroke-dasharray="5 4"></line>
      <line x1="${pad.left}" y1="${y(max)}"
            x2="${width - pad.right}" y2="${y(max)}"
            stroke="#d62728" stroke-dasharray="5 4"></line>
      <polyline points="${readings}" fill="none"
                stroke="#333" stroke-width="2"></polyline>
      ${values.map((value, i) =>
        `<circle cx="${x(i)}" cy="${y(value)}" r="3" fill="#333"></circle>`
      ).join('')}
      <text x="${pad.left}" y="14" fill="#1f77b4">min: ${min}</text>
      <text x="${width - pad.right}" y="14" text-anchor="end" fill="#d62728">max: ${max}</text>
      <text x="${pad.left}" y="${height - 8}">oldest</text>
      <text x="${width - pad.right}" y="${height - 8}" text-anchor="end">latest</text>
    </svg>`;
}
connectWebSocket();
</script></div>
)rawliteral"; // Globale variabele om de AJAX upload functie op te slaan
std::string htmlFilterConfig;   // Globale variabele om het NAVTEX Config formulier op te slaan
std::string htmlNavtexMessageList; // Unnumbered list
String htmlNavtexMessageListContainer; // Globale variabele om de NAVTEX Message List HTML op te slaan


// Hulpfunctie voor html generatie
auto escapeThisHtml = [](const std::string& value) {
  std::string escaped;
  escaped.reserve(value.length());
  for (char character : value) {
    switch (character) {
      case '&': escaped += "&amp;"; break;
      case '<': escaped += "&lt;"; break;
      case '>': escaped += "&gt;"; break;
      case '"': escaped += "&quot;"; break;
      case '\'': escaped += "&#39;"; break;
      default: escaped += character; break;
    }
  }
  return escaped;
};

// --- HULPFUNCTIES VOOR LOGBOEK ---
void pushLogToClients() {
  logUpdatePending = ws.count() > 0;
}

void addToLog(String msg, bool includeTimestamp = true) {
  if (xSemaphoreTake(eventLogMutex, pdMS_TO_TICKS(50)) != pdTRUE) {
    return;
  }
  std::string regel(126, ' '); // Reserveer geheugen voor logregel, voorkomt fragmentatie
  struct tm now_ts;
  if (includeTimestamp) {
    getLocalTime(&now_ts);
    // Formatteer de huidige tijd zodat de logger deze herkent
    char buf[40];
    strftime(buf, sizeof(buf), "%C%y%m%d %H%M%S", &now_ts);
    regel = fmt::format("[{}] {}<br>", buf, msg.c_str());
  } else {
    regel = fmt::format("{}<br>", msg.c_str());
  }
  eventLog += regel.c_str();
  int pos = 0, count = 0;
  while ((pos = eventLog.indexOf("<br>", pos + 1)) != -1) count++;
  if (count > maxLogLines) {
    eventLog = eventLog.substring(eventLog.indexOf("<br>") + 4);
  }
  xSemaphoreGive(eventLogMutex);
  pushLogToClients();
}

// Websocket Helper functions sending to all clients
void sendWsMessage(
    const char* window,
    const char* payload)
{
  if (xSemaphoreTake(wsSendJsonMutex, pdMS_TO_TICKS(50)) != pdTRUE) {
    Serial.println("WS send JSON mutex not available");
    return;
  }
  wsSendJsonDoc.clear();
  wsSendJsonDoc["window"] = window;
  wsSendJsonDoc["payload"] = payload;

  const size_t required = measureJson(wsSendJsonDoc);
  if (wsSendJsonDoc.overflowed() || required >= sizeof(wsSendJsonBuffer)) {
    xSemaphoreGive(wsSendJsonMutex);
    Serial.println("WS broadcast JSON exceeds available capacity");
    return;
  }
  const size_t written =
      serializeJson(wsSendJsonDoc, wsSendJsonBuffer, sizeof(wsSendJsonBuffer));
  if (written != required) {
    xSemaphoreGive(wsSendJsonMutex);
    Serial.println("WS broadcast serialization failed");
    return;
  }
  ws.textAll(wsSendJsonBuffer, written);
  xSemaphoreGive(wsSendJsonMutex);
  Serial.printf("free heap=%u, largest=%u\n",
            ESP.getFreeHeap(),
            ESP.getMaxAllocHeap());
}

// Websocket Helper functions sending to original caller
void sendWsClientMessage(
    const char* window,
    const char* payload,
    uint32_t recipient) {
  AsyncWebSocketClient* client = ws.client(recipient);
  if (client == nullptr ||
      client->shouldBeDeleted() ||
      client->status() != WS_CONNECTED ||
      !client->canSend()) {
    Serial.println("Client is gone or unavailable.");
    return;
  }

  StaticJsonDocument<384> responseDoc;
  responseDoc["window"] = window;
  responseDoc["payload"] = payload;

  size_t required = measureJson(responseDoc);
  if (required >= MAX_WS_JSON) {
    Serial.printf("WS payload too large (%u bytes)\n",(unsigned)required);
    addToLog("- SendWsClientMessage - WS payload too large");
    return;
  }
  String json;
  json.reserve(measureJson(responseDoc));
  size_t written = serializeJson(responseDoc, json);
  if (written == 0) {
    Serial.println("WS serialization failed");
    return;
  }
  client->text(json);
  Serial.printf("free heap=%u, largest=%u\n",
            ESP.getFreeHeap(),
            ESP.getMaxAllocHeap());
}
// another sender for measurements; it will avoid converting arrays to strings
void sendWsMeasureHistory(
    const float values[16])
{
  StaticJsonDocument<384> measureDoc;

  measureDoc["window"] = "measureHistory";

  JsonArray arr =
      measureDoc["payload"].to<JsonArray>();

  for (int i = 0; i < 16; i++)
  {
      arr.add(values[i]);
  }

  String json;
  json.reserve(measureJson(measureDoc));
  size_t written = serializeJson(measureDoc, json);
  if (written == 0) {
    Serial.println("History data serialization failed");
    return;
  }
  ws.textAll(json);
  Serial.printf("free heap=%u, largest=%u\n",
          ESP.getFreeHeap(),
          ESP.getMaxAllocHeap());
}

// a dedicated sender for large blocks
void sendWsClientResponse(
    const char* window,
    const std::string& text,
    const uint32_t requestId,
    uint32_t recipient)
{
  AsyncWebSocketClient* client = ws.client(recipient);
  if (client == nullptr ||
    client->shouldBeDeleted() ||
    client->status() != WS_CONNECTED ||
    !client->canSend()) {
    Serial.println("WebSocket client is no longer available");
    return;
  }
  if (xSemaphoreTake(wsSendJsonMutex, pdMS_TO_TICKS(50)) != pdTRUE) {
    Serial.println("WS send JSON mutex not available");
    return;
  }
  wsSendJsonDoc.clear();
  wsSendJsonDoc["window"] = window;
  wsSendJsonDoc["payload"] = text.c_str();
  wsSendJsonDoc["requestId"] = requestId;
  wsSendJsonDoc["status"] = "ok";

  const size_t required = measureJson(wsSendJsonDoc);
  const bool payloadTooLarge =
      wsSendJsonDoc.overflowed() || required >= sizeof(wsSendJsonBuffer);
  if (payloadTooLarge) {
    wsSendJsonDoc.clear();
    wsSendJsonDoc["window"] = window;
    wsSendJsonDoc["requestId"] = requestId;
    wsSendJsonDoc["status"] = "error";
    wsSendJsonDoc["payload"] = "Payload too large";
  }
  const size_t outputSize = measureJson(wsSendJsonDoc);
  const size_t written =
      serializeJson(wsSendJsonDoc, wsSendJsonBuffer, sizeof(wsSendJsonBuffer));
  if (written != outputSize) {
    xSemaphoreGive(wsSendJsonMutex);
    Serial.println("WS response serialization failed");
    return;
  }
  client->text(wsSendJsonBuffer, written);
  xSemaphoreGive(wsSendJsonMutex);
  if (payloadTooLarge) {
    Serial.printf("WS payload too large (%u bytes)\n", (unsigned)required);
    addToLog("- SendWsClientResponse - WS payload too large");
  }
  Serial.printf("free heap=%u, largest=%u\n",
            ESP.getFreeHeap(),
            ESP.getMaxAllocHeap());
}


NavtexMessage* head = nullptr;
std::map<std::string, NavtexMessage*> messageIndex;
uint32_t lastHash = 0;   // hash of previous $S transmission
const size_t MAX_NAVTEX_BLOCK_SIZE = 30720;
std::string textBlock;

std::string singleMsg(1024, '\0'); // reserve a single message
String htmlSubjectIndicatorDropdownOptions; // Globale variable om de gegenereerde Subject Indicator Dropdown HTML op te slaan
String htmlStationSelectorDropdownOptions; // Globale variable om de gegenereerde Station Selector Dropdown HTML op te slaan

// =========================
// FIND NAVTEX MESSAGE BY KEY
// =========================
NavtexMessage* findNavtexMessage(const std::string& messageKey) {
  auto indexEntry = messageIndex.find(messageKey);
  return indexEntry == messageIndex.end() ? nullptr : indexEntry->second;
}

// =========================
// EXTRACT STATION CODE
// =========================

std::string extractStation(const std::string& message) {
    if (message[0] == '>' && message.length() >= 3) {
      // Station is a single char
        return message.substr(1, 1);
    }
    return "N"; // Default value if not found
};

// =========================
// EXTRACT MESSAGE KEY
// =========================
std::string extractMessageKey(const std::string& message) {
  if (message[0] == '>' && message.length() >= 5) {
    return message.substr(1, 4);
  }

  return "NNNN"; // Default value if not found
};

// =========================
// EXTRACT Subject Indicator Character
// =========================

std::string extractSubjectIndicator(const std::string& message) {
    if (message[0] == '>' && message.length() >= 5) {
      // Subject is a single char
        return message.substr(2, 1);
    }
    return "*"; // Default value if not found
};

// =========================
// ADD MESSAGE TO LINKED LIST
// =========================

void addNavtexMessage(NavtexMessage*& listHead, const std::string& msg, const std::string& messageKey) {
  auto escapeHtml = [](const std::string& value) {
    std::string escaped;
    escaped.reserve(value.length());
    for (char character : value) {
      switch (character) {
        case '&': escaped += "&amp;"; break;
        case '<': escaped += "&lt;"; break;
        case '>': escaped += "&gt;"; break;
        case '"': escaped += "&quot;"; break;
        case '\'': escaped += "&#39;"; break;
        default: escaped += character; break;
      }
    }
    return escaped;
  };
  if (messageKey.length() == 4) { 
    if (!listHead) {
      // the first element receives listHead as next pointer, which is null pointer
      listHead = new NavtexMessage(escapeHtml(msg), messageKey);
      messageIndex.emplace(messageKey, listHead);
      Serial.println("Start van linked list met eerste NAVTEX bericht");
    } else {
      if (findNavtexMessage(messageKey)) {
        Serial.printf("Duplicaat bericht gevonden, niet toegevoegd. Sleutel: %s\n", messageKey.c_str());
        return;
      } else {
        // we update listHead pointing to a new NavtexMessage which we create with next reference to the original head
        NavtexMessage* newMsg = new NavtexMessage(escapeHtml(msg), messageKey);
        newMsg->next = listHead;
        listHead = newMsg;
        messageIndex.emplace(messageKey, newMsg);
        Serial.printf("NAVTEX bericht toegevoegd aan linked list. Sleutel: %s\n", messageKey.c_str());
      }
    }
  } else {
    Serial.printf("De sleutel van het Navtex bericht is niet lang genoeg: %s\n", messageKey.c_str());
  }
}

// Pas de selectie aan in de vector op basis van een label-match
void selectByLabel(std::vector<InputOption>& options, const std::string& targetLabel) {
    for (auto& opt : options) {
        // Zet op true als label matcht, anders op false (radio-logica)
        opt.isSelected = (strcmp(opt.label.c_str(), targetLabel.c_str()) == 0);
    }
}

// Pas de selectie aan in de vector op basis van een value-match
void selectByValue(std::vector<InputOption>& options, const std::string& targetValue) {
    for (auto& opt : options) {
        // Zet op true als value matcht, anders op false (radio-logica)
        opt.isSelected = (strcmp(opt.value.c_str(), targetValue.c_str()) == 0);
    }
}

// Handle date and time, hour 0-23, minute 0-59
const char* getCurrentClockEmoji(const int hour, const int minute) {
  // Convert to 12‑hour format
  int moduloTwelveHour = hour % 12;
  // Determine index (0–23)
  int index = moduloTwelveHour * 2 + (minute >= 30 ? 1 : 0);
  return clockFaces[index];
}

// Genereer HTML Dropdown string
std::string buildDropdownHtml(const std::vector<InputOption>& options, const std::string& name) {
    std::string rows;
    for (const auto& opt : options) {
        rows += fmt::format("  <option value=\"{}\"{}>{}</option>\n", 
                            opt.value, opt.isSelected ? " selected" : "", opt.label);         
    }
    return fmt::format("<select name=\"{}\">\n{}</select>", name, rows);
}

// Genereer HTML Radio string
std::string buildRadioHtml(const std::vector<InputOption>& options, const std::string& groupName) {
    std::string rows;
    for (const auto& opt : options) {
        rows += fmt::format("  <input type=\"radio\" id=\"{}\" name=\"{}\" value=\"{}\"{}>\n", 
                            opt.id, groupName, opt.value, opt.isSelected ? " checked" : "");
        rows += fmt::format("  <label for=\"{}\">{}</label><br>\n", opt.id, opt.label);
    }
    return fmt::format("<fieldset>\n{}</fieldset>", rows);
}

void createParityOptions() {
  // --- Maak de radiobutttons voor parity opties
  // 1. Simuleer een wijziging op basis van tekst
  std::string choice = "No Parity"; // Dit zou kunnen komen van een gebruikersinvoer
  selectByLabel(parityOptions, choice);

  // 3. Bouw de verschillende UI componenten
  //std::string dropdown = buildDropdownHtml(myOptions, "drank_select");
  std::string radio    = buildRadioHtml(parityOptions, "parity_group");
}

void recreateFilterDropdownHtml() {
  // Build Subject Indicator HTML Dropdown
  std::string subjectIndicatorToFilterStr(myCfg.subjectIndicatorToFilter.c_str());
  selectByValue(subjectIndicators, subjectIndicatorToFilterStr);
  htmlSubjectIndicatorDropdownOptions = buildDropdownHtml(subjectIndicators, "subjectIndicator_group").c_str();

  // Build Station Selector HTML Dropdown
  std::string stationSelectorToFilterStr(myCfg.stationCodeToFilter.c_str());
  selectByValue(stationSelectors, stationSelectorToFilterStr);
  htmlStationSelectorDropdownOptions = buildDropdownHtml(stationSelectors, "stationSelector_group").c_str();
}

void recreateHtmlFilterConfig(std::string& uiFilterConfig) {
  String thisFilterConfig = R"rawliteral(<br>
<div class='box'>
    <input type="checkbox" id="filterToggle" class="custom-check">
    <label for="filterToggle" class="knop-stijl">
      <span class="status-icon"></span>
        Station Filter [<span id='filterFace'>)rawliteral"+ myCfg.stationCodeToFilter + R"rawliteral(|)rawliteral" + myCfg.subjectIndicatorToFilter + R"rawliteral(</span>]
    </label>
    <div class="content"><p>
      <form id='updateFilter' onsubmit="requestFilterSynched(event)">
        <p>Station</p>)rawliteral" + htmlStationSelectorDropdownOptions + R"rawliteral(
        <p>Subject</p>)rawliteral" + htmlSubjectIndicatorDropdownOptions + R"rawliteral(
        <div class='secDiv'>
        <input type='submit' class='btn' value='Bewaar'>
        </div>
      </form>
    </div>
</div>
</div><!-- end of htmlMessageListContainer -->
)rawliteral";
  uiFilterConfig = thisFilterConfig.c_str();
}

void serviceLogUpdates() {
  const unsigned long now = millis();
  if (logUpdatePending && now - lastLogPushMs >= LOG_PUSH_INTERVAL_MS) {
    if (xSemaphoreTake(eventLogMutex, pdMS_TO_TICKS(50)) != pdTRUE) {
      return;
    }
    // --- Here, the windowName 'logArea' is also the DOM with id 'logArea'
    sendWsMessage("logArea", eventLog.c_str());
    logUpdatePending = false;
    lastLogPushMs = now;
    xSemaphoreGive(eventLogMutex);
  }
}

void sendMeasure(String measure) {

  std::string regel(126, ' '); // Reserveer geheugen voor measure history zoals [{min: 12.1, max: 14.8}, ...],
  struct tm now_ts;

  getLocalTime(&now_ts);
  // Formatteer de huidige tijd zodat de logger deze herkent
  char buf[40];
  strftime(buf, sizeof(buf), "%C%y%m%d %H%M%S", &now_ts);
  regel = fmt::format("[{}] {}<br>", buf, measure.c_str());
  eventLog += regel.c_str();


  sendWsMessage("measureHistory", regel.c_str());
}

// --- LITTLEFS BESTANDSBEHEER ---
void saveToFlash() {
  File f = LittleFS.open(CFG_PATH, "w");
  if (f) {
    f.println(myCfg.version);
    f.println(myCfg.ssid);
    f.println(myCfg.pass);
    f.println(myCfg.mdns);
    f.println(String(myCfg.baud));
    std::vector<String> validParities = {"N", "E", "O"};
    if (find(validParities.begin(), validParities.end(), myCfg.parity) != validParities.end()) {
      f.println(myCfg.parity);
    } else {
      f.println("N"); // Default to "N" if invalid
    }
    std::vector<String> validStopBits = {"1", "1.5", "2"};
    if (find(validStopBits.begin(), validStopBits.end(), myCfg.stopBits) != validStopBits.end()) {
      f.println(myCfg.stopBits);
    } else {
      f.println("1"); // Default to "1" if invalid
    }
    std::vector<String> validDataBits = {"5", "6", "7", "8"};
    if (find(validDataBits.begin(), validDataBits.end(), myCfg.dataBits) != validDataBits.end()) {
      f.println(myCfg.dataBits);
    } else {
      f.println("8"); // Default to "8" if invalid
    }
    std::vector<String> validRTCStatus = {"0", "1"};
    if (find(validRTCStatus.begin(), validRTCStatus.end(), myCfg.hasRTC) != validRTCStatus.end()) {
      f.println(myCfg.hasRTC);
    } else {
      f.println("0"); // Default to "0" if invalid
    }
    std::vector<String> validBMPStatus = {"0", "1"};
    if (find(validBMPStatus.begin(), validBMPStatus.end(), myCfg.hasBME) != validBMPStatus.end()) {
      f.println(myCfg.hasBME);
    } else {
      f.println("0"); // Default to "0" if invalid
    }
    f.close();
    Serial.println("Configuration saved to flash.");
  }
  uint8_t parity =
  (myCfg.parity == "N") ? 0 :
  (myCfg.parity == "E") ? 2 :
  (myCfg.parity == "O") ? 3 : 0;

  uint8_t stopbits = (myCfg.stopBits == "2") ? 1 : 0;   // 0 = 1 stop, 1 = 2 stops
  uint8_t databits = (myCfg.dataBits == "7") ? 0 : 1;   // 0 = 7 bits, 1 = 8 bits

  
  // As one-liner:
  // configuration_UART1 = ( ( ( bit_parite * 4 ) + ( longueur_donnees == 7 ? 0 : 2 ) + ( bit_arret ? 1 : 0 ) )[ "emgo\x95\x9D\x97\x9F\x85\x8D\x87\x8F" ] ) - 'a';
  uint8_t configuration_UART =
    (parity << 2) | (databits << 1) | stopbits;

  // Build Parity HTML Radio
  std::string parityStr(myCfg.parity.c_str());
  selectByValue(parityOptions, parityStr);
  parityRadioOptions = buildRadioHtml(parityOptions, "parity_group");

  // Build Stop Bits HTML Radio Buttons
  std::string stopBitsStr(myCfg.stopBits.c_str());
  selectByValue(stopBitOptions, stopBitsStr);
  stopBitRadioOptions = buildRadioHtml(stopBitOptions, "stopBits_group");

  // Build Data Bits HTML Radio Buttons
  std::string dataBitsStr(myCfg.dataBits.c_str());
  selectByValue(dataBitOptions, dataBitsStr);
  dataBitRadioOptions = buildRadioHtml(dataBitOptions, "dataBits_group");
}

void loadFromFlash() {
  if (!LittleFS.exists(CFG_PATH)) {
    saveToFlash(); // Maak bestand aan met defaults bij eerste keer
    return;
  }
  File f = LittleFS.open(CFG_PATH, "r");
  if (f) {
    myCfg.version = f.readStringUntil('\n'); myCfg.version.trim();
    addToLog("Wifi Bridge version " + myCfg.version + ";");
    myCfg.ssid = f.readStringUntil('\n'); myCfg.ssid.trim();
    myCfg.pass = f.readStringUntil('\n'); myCfg.pass.trim();
    myCfg.mdns = f.readStringUntil('\n'); myCfg.mdns.trim();
    String baudAsString = f.readStringUntil('\n'); baudAsString.trim();
    if(baudAsString.length() > 0) myCfg.baud = baudAsString.toInt();
    myCfg.parity = f.readStringUntil('\n'); myCfg.parity.trim(); // Parity als string (N, E, O)
    myCfg.stopBits = f.readStringUntil('\n'); myCfg.stopBits.trim();
    myCfg.dataBits = f.readStringUntil('\n'); myCfg.dataBits.trim();
    myCfg.hasRTC = f.readStringUntil('\n'); myCfg.hasRTC.trim();
    myCfg.hasBME = f.readStringUntil('\n'); myCfg.hasBME.trim();
    // For the moment, this version of myCfg does not store stationCodeToFilter nor subjectIndicatorToFilter
    myCfg.stationCodeToFilter = "T"; // Default to Oostende Radio
    myCfg.subjectIndicatorToFilter = "A"; // Default to Navigational Warnings
    f.close();
  }

  uint8_t parity =
    (myCfg.parity == "N") ? 0 :
    (myCfg.parity == "E") ? 2 :
    (myCfg.parity == "O") ? 3 : 0;

  uint8_t stopbits = (myCfg.stopBits == "2") ? 1 : 0;   // 0 = 1 stop, 1 = 2 stops
  uint8_t databits = (myCfg.dataBits == "7") ? 0 : 1;   // 0 = 7 bits, 1 = 8 bits

  
  // As one-liner:
  // configuration_UART1 = ( ( ( bit_parite * 4 ) + ( longueur_donnees == 7 ? 0 : 2 ) + ( bit_arret ? 1 : 0 ) )[ "emgo\x95\x9D\x97\x9F\x85\x8D\x87\x8F" ] ) - 'a';
  uint8_t configuration_UART =
    (parity << 2) | (databits << 1) | stopbits;

  // Build Parity HTML Radio
  std::string parityStr(myCfg.parity.c_str());
  selectByValue(parityOptions, parityStr);
  parityRadioOptions = buildRadioHtml(parityOptions, "parity_group").c_str();

  // Build Stop Bits HTML Dropdown
  std::string stopBitsStr(myCfg.stopBits.c_str());
  selectByValue(stopBitOptions, stopBitsStr);
  stopBitRadioOptions = buildRadioHtml(stopBitOptions, "stopBits_group").c_str();

  // Build Data Bits HTML Dropdown
  std::string dataBitsStr(myCfg.dataBits.c_str());
  selectByValue(dataBitOptions, dataBitsStr);
  dataBitRadioOptions = buildRadioHtml(dataBitOptions, "dataBits_group");

  recreateFilterDropdownHtml();
  recreateHtmlFilterConfig(htmlFilterConfig);
}

void setSystemTimeFromRTC() { // Synchroniseer systeemklok met RTC
  DateTime now = rtc.now();

  struct tm t;
  t.tm_year = now.year() - 1900;
  t.tm_mon  = now.month() - 1;
  t.tm_mday = now.day();
  t.tm_hour = now.hour();
  t.tm_min  = now.minute();
  t.tm_sec  = now.second();
  t.tm_isdst = -1;  // auto-detect DST

  time_t epoch = mktime(&t);
  struct timeval tv;
  tv.tv_sec = epoch;
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
}

// Cast wallclock time to global variable and update Html button representation
std::string castWallClockTime() {
  std::string wallClock;
  // Obtain proper clock face based on system time
  struct tm now_ts;
  getLocalTime(&now_ts);
  int y    = now_ts.tm_year + 1900;
  int m   = now_ts.tm_mon + 1;
  int d   = now_ts.tm_mday;
  int wallClockHour = now_ts.tm_hour;
  int wallClockMinute = now_ts.tm_min;
  int wallClockSecond = now_ts.tm_sec;

  std::string clockFace = getCurrentClockEmoji(wallClockHour, wallClockMinute); // Voorbeeld: 14:45
  std::string wallClockTime = fmt::format("{:02d}:{:02d}:{:02d}", wallClockHour, wallClockMinute, wallClockSecond);
  wallClock = fmt::format("{} {}", clockFace, wallClockTime);
  Serial.print("Casted wallClock: ");
  Serial.println(wallClockTime.c_str());
  return wallClock;
}

// Read out BME temperature, pressure and humidity
void ReadBME280() {
  auto temperature = String(bme.getTemperature()) + " °C";
  auto pressure = String(bme.getPressure() / 100.0) + " hPa";
  auto humidity = String(bme.getHumidity()) + " %";

  String measurements = temperature + ", " + pressure + ", " + humidity;
  Serial.println(measurements);

  return;
}

// --- WEB INTERFACE HTML ---
const String UI_SAFE_MODE_DESC = "Verbonden via Access Point (192.168.4.1)";
const String SAFE_MODE_BG_COLOR = "#fff0f0";
const String NORMAL_BG_COLOR = "#f4f7f6";

// Lees lettertekens totdat einde bereikt is
bool readUntilSequence(HardwareSerial& serial,
                       std::string& result)
{
  std::string lineBuffer; // create our own buffer
  lineBuffer.reserve(513); // reserve space for 512 chars + null terminator
  char c; // we will need it at 3 places
  for (int maxLoop = 0; maxLoop < 8; ++maxLoop) {
    while (serial.available()) {
      c = serial.read();
      if (c == '\n') {
        result += lineBuffer.c_str();  // original line remains unchanged
        lineBuffer.clear();
      } else if (lineBuffer.size() < 512) { // Prevent buffer overflow
        lineBuffer += c;
      };
      delay(2);
    }
    delay(4);
  }
    Serial.printf("free heap=%u, largest=%u\n",
          ESP.getFreeHeap(),
          ESP.getMaxAllocHeap());
  return true;
};

// Build HTML for the filtered NAVTEX messages.
void createNavtexMessageDisplayList(std::string& messageList, const char stationCode, const char subjectIndicator) {
  std::string myCfgFilter = fmt::format("{0}{1}", stationCode, subjectIndicator).c_str();
  messageList.clear();
  messageList = "<ul class='tabular-list'>";
  NavtexMessage* current = head;
  if (current) {
    while (current) {
      std::string thisFilter = current->messageKey.substr(0, 2); // Extract station code from message key
      char thisSubject = current->messageKey[1]; // Extract subject indicator from message key 
      if (myCfgFilter.compare(thisFilter) == 0 || thisSubject == char('D') || myCfgFilter.compare("**") == 0) {
        messageList += "<li><article><h4>";
        messageList += current->messageKey;
        messageList += "</h4><pre>";
        messageList += current->raw;
        messageList += "</pre></article></li>";
      };
      current = current->next;
    }
  } else {
    messageList += "<li><article><h4>Lege lijst</h4></article></li>";
  };
  messageList += "</ul>";
}

void onWsEvent(
    AsyncWebSocket *server,
    AsyncWebSocketClient *client,
    AwsEventType type,
    void *arg,
    uint8_t *data,
    size_t len)
{
    (void)server;
    (void)arg;
    String logCopy;
    switch (type)
    {
        case WS_EVT_CONNECT:
        {
            Serial.printf("WS CONNECT %u\n", client->id());
            // Optional: send current log immediately
            // sendHtmlLog(client->id(), logCopy);
            break;
        }
        case WS_EVT_DISCONNECT:
        {
            Serial.printf("WS DISCONNECT %u\n", client->id());
            break;
        }
        case WS_EVT_DATA:
        {
            // len is already available as site_t len through WebSocket callback
            if (len > 384) {
              Serial.println("WS message too large");
              addToLog("WS message too large");
              break;
            }

            if (xSemaphoreTake(wsJsonDocMutex, pdMS_TO_TICKS(50)) != pdTRUE) {
              Serial.println("WS JSON mutex not available");
              addToLog("WS JSON mutex not available");
              break;
            }
            UiCommand cmd{};
            wsJsonDoc.clear();
            DeserializationError err =
                deserializeJson(wsJsonDoc, data, len);
            if (err == DeserializationError::NoMemory)
            {
                Serial.printf(
                    "WS JSON document capacity too small %u: %s\n",
                    client->id(),
                    err.c_str());
                addToLog("WS JSON error: No memory");
                xSemaphoreGive(wsJsonDocMutex);
                break;
            } else if (err)
            {
                Serial.printf(
                    "WS JSON error from %u: %s\n",
                    client->id(),
                    err.c_str());
                addToLog("WS JSON error: " + String(err.c_str()));
                xSemaphoreGive(wsJsonDocMutex);
                break;
            }
            cmd.clientId = client->id();
            cmd.status[0] = '\0'; // Initialiseer status als lege string

            if (!wsJsonDoc.containsKey("requestId") || !wsJsonDoc["requestId"].is<uint32_t>()){
              cmd.requestId = uint32_t{0};
            } else {
              cmd.requestId =
                  wsJsonDoc["requestId"].as<uint32_t>();
            }
            const char *command =
                wsJsonDoc["command"] | "";

            const char *window =
                wsJsonDoc["window"] | "";
            strlcpy(
                cmd.window,
                window,
                sizeof(cmd.window));

            if (strcmp(command, "receive") == 0)
            {
                cmd.type = UI_COMMAND_RECEIVE;
                cmd.payload[0] = '\0';
            }
            else if (strcmp(command, "gettime") == 0)
            {
                cmd.type = UI_COMMAND_GETTIME;
                cmd.payload[0] = '\0';
            }
            else if (strcmp(command, "write") == 0)
            {
                cmd.type = UI_COMMAND_WRITE;
                const char *payload =
                    wsJsonDoc["payload"] | "";
                strlcpy(
                    cmd.payload,
                    payload,
                    sizeof(cmd.payload));
            }
            else if (strcmp(command, "filter") == 0)
            {
                cmd.type = UI_COMMAND_FILTER;
                const char *payload =
                    wsJsonDoc["payload"] | "";
                if (strlen(payload) == 0) {
                  addToLog("Filter request does not have valid payload", false);
                  xSemaphoreGive(wsJsonDocMutex);
                  break;
                } else {
                // expected:  %c|%c  to indicate stationCodeToFilter | subjectIndicatorToFilter. Example: T|A
                strlcpy(
                    cmd.payload,
                    payload,
                    sizeof(cmd.payload));
                }
            }
            else
            {
                Serial.printf(
                    "WS unknown command from %u: %s\n",
                    client->id(),
                    command);

                xSemaphoreGive(wsJsonDocMutex);
                break;
            }  // end of command parsing
            // we release the wsJsonDoc Mutex
            xSemaphoreGive(wsJsonDocMutex);
            if (xQueueSend(uiCommandQueue, &cmd, 0) != pdPASS)
            {
                Serial.println(
                    "uiCommandQueue full, command dropped");
                sendWsClientResponse(
                    cmd.window,
                    "Command queue full, command dropped",
                    cmd.requestId,
                    cmd.clientId);
            }
            break;
        }
        case WS_EVT_PONG:
        {
            // Usually ignored
            break;
        }
        case WS_EVT_ERROR:
        {
            Serial.printf(
                "WS ERROR %u\n",
                client->id());
            break;
        }
        default:
        {
            break;
        }
    }
}


void createHtmlTemplates() {
  // WebSocket Script
  // CSS
  // Set page background color based on safe mode status
  String pageBackgroundColor = safeModeActive ? SAFE_MODE_BG_COLOR : NORMAL_BG_COLOR;
  if(safeModeActive) {
    htmlSafeModeHeader = "<h2 style='color:red;'>⚠️ SAFE MODE ACTIEF</h2><p>" + UI_SAFE_MODE_DESC + "</p>";
  } else {
    htmlSafeModeHeader = "<h2>ESP32-C3 SuperMini Bridge</h2>";
  }

  // WiFi Config
  htmlWifiConfig = R"rawliteral(
<div class='container'><div class='box'>
  <h3>📶 Netwerk Instellingen</h3>
  <form action='/savecfg' method='POST'>
    <label>SSID:<input name='s' type='text' value=')rawliteral" + myCfg.ssid + R"rawliteral(' required autocomplete='SSID name'></label>
    <label>Password:<input name='p' type='password' value='' placeholder='Leave blank to keep current' autocomplete='new-password'></label>
    <label>mDNS:<input name='m' type='text' value=')rawliteral" + myCfg.mdns + R"rawliteral(' required></label>
    <label>Baudrate:<input name='b' type='text' value=')rawliteral" + String(myCfg.baud) + R"rawliteral(' required></label>
    <p>Parity</p>)rawliteral" + parityRadioOptions.c_str() + R"rawliteral(
    <p>Data Bits</p>)rawliteral" + dataBitRadioOptions.c_str() + R"rawliteral(
    <p>Stop Bits</p>)rawliteral" + stopBitRadioOptions.c_str() + R"rawliteral(
    <div class='secDiv'>
    <input type='submit' class='btn' value='Opslaan & Herstarten' style='background:#28a745;'>
    <div class='box'><button type='button' onclick="window.location='/'">Hoofdmenu</button></div>
    </div>
  </form>
</div>
)rawliteral";

String thisWallClock = globalWallClock.c_str();
htmlDeviceHeader = R"rawliteral(
<div class='container'><div class='box'>
  <h3>🔧 Instellingen</h3>
  <!-- Toggle: Instellingen -->
  <input type="checkbox" id="instToggle" class="custom-check">
  <label for="instToggle" class="knop-stijl">
    <span class="status-icon"></span>
    Uitklappen
  </label>
  <div class="content"><p>
  <table><tbody><tr><th>Configuratie</th></tr>
    <tr><td><div class='box'><button onclick='window.location="/getclock"'> <span id='clockFace'>)rawliteral" + thisWallClock + R"rawliteral(</span> </button></div></td><td>Versie:</td><td>)rawliteral" + myCfg.version + R"rawliteral(</td></tr>
    <tr><td>Communicatie:</td><td>BaudRate:</td><td>)rawliteral" + String(myCfg.baud) + R"rawliteral(</td></tr>
    <tr><td></td><td>Data Bits:</td><td>)rawliteral" + myCfg.dataBits + R"rawliteral(</td></tr>
    <tr><td></td><td>Parity:</td><td>)rawliteral" + myCfg.parity + R"rawliteral(</td></tr>
    <tr><td></td><td>Stop Bits:</td><td>)rawliteral" + myCfg.stopBits + R"rawliteral(</td></tr>
    </tbody>
  </table><div class='box'><button onclick='window.location="/device"'>Wijzig</button></div></p>
</div>
</div>
)rawliteral";
};


bool readNavtexText(std::string& thisTextBlock) {
  bool freshData = false;
  Serial.println("Flushing readbuffer before requesting NAVTEX block");
  while (Serial1.available()) {
    Serial1.read(); // Clear any remaining data in the buffer to avoid overflow
    delay(2);
  }
  Serial1.println("$S");
  functionEnteredTime = millis();
  if (!Serial1.available()) {
    Serial.println("Engaging data ready");
    while (!Serial1.available()) {
      if (millis() - functionEnteredTime > 10000) { // 10 seconds timeout
        Serial.println("Timeout waiting for data on Serial1.");
        addToLog("<b>UART:</b> Timeout waiting for Navtex response.");
        break;
      }
      delay(4);
    }
  }
  bool readSuccess = false;
  for (int outerLoop = 0; outerLoop < 2; ++outerLoop) {
    readSuccess = readUntilSequence(Serial1, thisTextBlock);
  }
  if (readSuccess) {
  // NAVTEX messages always start with '>'
    uint32_t  currentHash = fnv1aHash(thisTextBlock);
    Serial.printf("We got the block of text. Size: %u\n", textBlock.length());
    if (currentHash != lastHash) { // we have a text block that is different from the last one
      size_t pos = 0;
      size_t start;
      size_t end;
      size_t blockSize = thisTextBlock.size(); // efficiënter zo om de lengte maar één keer te berekenen
      singleMsg.clear();
      while (pos < blockSize) {
        start = thisTextBlock.find('>', pos);
        if (start == std::string::npos) break;   // no more starts

        end = thisTextBlock.find('<', start + 1);
        if (end == std::string::npos) break;     // no matching end

        // Keep everything between > and <, including the delimiters
        std::string singleMsg = thisTextBlock.substr(start, end - start + 1);

        std::string thisStation = extractStation(singleMsg);
        std::string thisSubject = extractSubjectIndicator(singleMsg);
        std::string thisKey = extractMessageKey(singleMsg);
        // De logica om de binnenkomende berichten te filteren op basis van station en subject indicator gebeurt elders
        addNavtexMessage(head, singleMsg, thisKey);
        Serial.printf(
          "Obtained message from station: %s with subject: %s\n",
          thisStation.c_str(),
          thisSubject.c_str()
        );
        pos = end + 1;                      // continue after this block
        delay(1); // kleine vertraging om de ESP32 niet te overbelasten
      };
      freshData = true;
    } else {
      Serial.println("Received NAVTEX block is identical to the last one, ignoring.");
      addToLog("<b>RECEIVE:</b>Navtex messages are unchanged.");
    };
    lastHash = currentHash;
    Serial.println("NAVTEX message received and processed.");
  }
  delay(10);
  Serial.println("Flushing readbuffer");
  while (Serial1.available()) {
    Serial1.read(); // Clear any remaining data in the buffer to avoid overflow
  }
  thisTextBlock.clear(); // Clear the text block after processing to free memory
  return freshData; /* Indicate we have to rebuild htmlNavtexMessageList */
}

void sendHtmlResponse(AsyncWebServerRequest *request, std::string body) {
  const std::shared_ptr<std::string> responseBody =
      std::make_shared<std::string>(std::move(body));
  const size_t contentLength = responseBody->size();
  AsyncWebServerResponse *response = request->beginResponse(
      "text/html; charset=UTF-8",
      contentLength,
      [responseBody](uint8_t *buffer, size_t maxLength, size_t index) {
        if (index >= responseBody->size()) {
          return size_t{0};
        }
        size_t bytesToCopy = responseBody->size() - index;
        if (bytesToCopy > maxLength) {
          bytesToCopy = maxLength;
        }
        memcpy(buffer, responseBody->data() + index, bytesToCopy);
        return bytesToCopy;
      });
  if (response == nullptr) {
    Serial.println("Failed to create HTML response");
    request->send(500, "text/plain", "Unable to create HTML response.");
    return;
  }
  request->send(response);
}

void handleRoot(AsyncWebServerRequest *request) {
  String htmlNavtexMessageListContainer; // Declare outside the if-else to ensure scope
  // Haal op een veilige manier htmlNavtexMessageListContainer op
  if (xSemaphoreTake(htmlNavtexMessageListMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    htmlNavtexMessageListContainer = fmt::format("<div class='box'><h3>Ontvangen NAVTEX Berichten</h3><span id='msgList'>{}</span><br><div class='box'><button onclick='requestSynched(\"receive\", \"msgList\", undefined, this)'>Refresh</button></div>", htmlNavtexMessageList).c_str();
    xSemaphoreGive(htmlNavtexMessageListMutex);
  } else {
    request->send(503, "text/plain", "Host busy, retry later.");
    return;
  }
  createHtmlTemplates(); // Regenerate templates to update dynamic content like clock emoji
  const String& pageSpecificHtml =
      safeModeActive ? htmlWifiConfig : htmlDeviceHeader;
  const size_t outputSize =
      htmlHeaderString.length() +
      htmlCSS.length() +
      htmlSafeModeHeader.length() +
      pageSpecificHtml.length() +
      htmlUartSend.length() +
      htmlNavtexMessageListContainer.length() +
      htmlFilterConfig.length() +
      htmlLog.length() +
      htmlJavascriptFunction.length();

  std::string localOutput;
  localOutput.reserve(outputSize);
  const auto appendString = [&localOutput](const String& part) {
    localOutput.append(part.c_str(), part.length());
  };
  appendString(htmlHeaderString);
  appendString(htmlCSS);
  appendString(htmlSafeModeHeader);
  appendString(pageSpecificHtml);
  appendString(htmlUartSend);
  appendString(htmlNavtexMessageListContainer);
  localOutput.append(htmlFilterConfig);
  appendString(htmlLog);
  appendString(htmlJavascriptFunction);

  sendHtmlResponse(request, std::move(localOutput));
}

// Herstart
void systemConfig() {
  Serial.println("System config by button push...");
  addToLog("System config by button push...");
  safeModeActive = true;
  delay(500);
}

void recoverI2C() {
  pinMode(SDA, INPUT_PULLUP);
  pinMode(SCL, OUTPUT);
  digitalWrite(SCL, HIGH);
  delay(5);

  // if SDA is held LOW by a slave device, pulse SCL up to 9 times to release it
  if (digitalRead(SDA) == LOW) {
    for (int i = 0; i < 9; i++) {
      digitalWrite(SCL, LOW);
      delayMicroseconds(10);
      digitalWrite(SCL, HIGH);
      delayMicroseconds(10);
      if (digitalRead(SDA) == HIGH) break;
    }
  }
  // Generate a STOP condition
  pinMode(SDA, OUTPUT);
  digitalWrite(SDA, LOW);
  delayMicroseconds(10);
  digitalWrite(SCL, HIGH);
  delayMicroseconds(10);
  digitalWrite(SDA, HIGH);
  delayMicroseconds(10);
}

bool findI2Cdevice(const uint8_t address, const std::string& deviceName) {
  if (deviceName == "BME") {
    return true;
  }
  Wire.beginTransmission(address);
  uint8_t I2C_endTransmission = Wire.endTransmission();
  bool device_status = (I2C_endTransmission == 0) ? true : false; // 0 = device gevonden, 1 of andere waarde = device niet gevonden
  if (!device_status) {
    Serial.printf("%s niet gevonden op I2C bus\n", deviceName.c_str());
    addToLog("device niet gevonden op I2C bus");
  } else {
    Serial.printf("%s gevonden op I2C bus\n", deviceName.c_str());
    addToLog("device gevonden op I2C bus");
  }
  // temporarily scan them
  for (uint8_t address = 1; address < 127; address++) {
    Wire.beginTransmission(address);

    uint8_t error = Wire.endTransmission();

    if (error == 0) {
        Serial.printf("Found I2C device: 0x%02X\n", address);
    }
  }
  return device_status;
}

// --- SETUP ---
void setup() {
  recoverI2C();
  lastHash = 0; /* Explicitely set lastHash to start value */
  runOnce = true;
  textBlock.reserve(MAX_NAVTEX_BLOCK_SIZE);
  timeWallClockCasted = millis();
  timeBMERead = millis(); // Initialize BME280 read timer
  globalWallClock.reserve(26); // Reserveer geheugen voor de wall clock string
  globalWallClock = castWallClockTime(); // Verstekwaarde voor de clock face
  wsJsonDocMutex = xSemaphoreCreateMutex();
  wsSendJsonMutex = xSemaphoreCreateMutex();
  htmlFilterConfigMutex = xSemaphoreCreateMutex();
  htmlNavtexMessageListMutex = xSemaphoreCreateMutex();
  eventLogMutex = xSemaphoreCreateMutex();
  uiCommandQueue = xQueueCreate(8, sizeof(UiCommand)); // Queue for UI commands, max 8 commands, each of size uint8_t


  setenv("TZ", "CET-1CEST,M3.5.0/02:00:00,M10.5.0/03:00:00", 1);
  tzset();

  Serial.begin(115200); // USB-CDC
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);

  if (!LittleFS.begin(true)) {
    delay(1000);
    Serial.println("FS Fout");
    return;
  }

  if (htmlFilterConfigMutex == NULL || htmlNavtexMessageListMutex == NULL || eventLogMutex == NULL || uiCommandQueue == NULL || wsJsonDocMutex == NULL || wsSendJsonMutex == NULL) {
    Serial.println("Failed to create synchronization objects");
    while (1) {
      delay(1000); // Stop execution if mutex creation fails
    }
  }

  loadFromFlash(); // Laad configuratie van flash, vult myCfg en bouwt HTML componenten op basis van configuratie
  // RTC Initialisatie
  // Recover I2C
  Serial.println("Recover I2C");
  recoverI2C();
  Serial.println("Begin Wire");
  Wire.begin(SDA, SCL);

  Serial.println("Begin RTC");
  bool RTC_status = findI2Cdevice(RTC_DS3231_ADDRESS, "RTC");
  signalHardwareChange = false; // Variabele om aan te geven dat er nieuwe hardware is gedetecteerd, kan later worden gebruikt voor notificaties
  if (myCfg.hasRTC == "1" && !RTC_status) {
    // Als de configuratie aangeeft dat er een RTC is, maar we kunnen deze niet bereiken, log dan een fout
    Serial.println("Configuratie geeft aan dat er een RTC is, maar deze is niet bereikbaar.");
    addToLog("Configuratie geeft aan dat er een RTC is, maar deze is niet bereikbaar.");
    signalHardwareChange = true; // We geven aan dat de hardware niet meer bereikbaar is
  } else if (myCfg.hasRTC == "0" && RTC_status) {
    // Als de configuratie aangeeft dat er geen RTC is, maar we kunnen er wel een bereiken, log dan een waarschuwing
    Serial.println("Nieuw apparaat (RTC) gevonden.)");
    addToLog("Nieuw apparaat (RTC) gevonden.");
    signalHardwareChange = true; // Deze variabele kan later worden gebruikt om gebruikers te informeren over nieuwe hardware detectie, bijvoorbeeld via een melding op de webinterface
  }
  myCfg.hasRTC = (RTC_status) ? "1" : "0"; // Update configuratie op basis van RTC detectie

  if (!rtc.begin()) {
    Serial.println("RTC niet gevonden");
    addToLog("RTC niet gevonden");
    myCfg.hasRTC = "0"; // Update configuratie alsnog RTC niet gevonden
    
  } else {
    if (rtc.lostPower()) {
      Serial.println("RTC heeft stroom verloren, tijd opnieuw instellen.");
      addToLog("RTC heeft stroom verloren, tijd opnieuw instellen.");
      DateTime fallBackTime = DateTime(F(__DATE__), F(__TIME__)); // Compileertijd als fallback
      rtc.adjust(fallBackTime);
    }
    setSystemTimeFromRTC(); // Zet systeemklok direct bij opstarten
    struct tm t;
    if (!getLocalTime(&t)) {
      Serial.println("RTC tijd niet gesynchroniseerd");
      addToLog("RTC tijd niet gesynchroniseerd");
    }
  }

  Serial.println("Begin BME");
    bool BME_status = false;
  // bool BME_status =  findI2Cdevice(BME_280_ADDRESS, "BME");
  if (myCfg.hasBME == "1" && !BME_status) {
    // Als de configuratie aangeeft dat er een BME280 is, maar we kunnen deze niet bereiken, log dan een fout
    Serial.println("Configuratie geeft aan dat er een BME280 is, maar deze is niet bereikbaar.");
    addToLog("Configuratie geeft aan dat er een BME280 is, maar deze is niet bereikbaar.");
    signalHardwareChange = true; // We geven aan dat de hardware niet meer bereikbaar is
  } else if (myCfg.hasBME == "0" && BME_status) {
    // Als de configuratie aangeeft dat er geen BME280 is, maar we kunnen er wel een bereiken, log dan een waarschuwing
    Serial.println("Nieuw apparaat (BME280) gevonden.)");
    addToLog("Nieuw apparaat (BME280) gevonden.");
    signalHardwareChange = true; // Deze variabele kan later worden gebruikt om gebruikers te informeren over nieuwe hardware detectie, bijvoorbeeld via een melding op de webinterface
  }
  myCfg.hasBME = (BME_status) ? "1" : "0"; // Update configuratie op basis van BME280 detectie
  if (BME_status) {
    Serial.println("Start BME");
    bme.begin(Bme280TwoWireAddress::Primary);
    bme.setSettings(Bme280Settings::indoor());
    delay(20000);
  } else {
    Serial.println("No BME");
  }

  if (signalHardwareChange) {
    saveToFlash(); // Sla de bijgewerkte configuratie op als er een verandering in hardware status is gedetecteerd
    signalHardwareChange = false; // Reset de hardware change indicator
  }
  
  htmlNavtexMessageListContainer = fmt::format("<div class='box'><h3>Ontvangen NAVTEX Berichten</h3><br><span id='msgList'>Lege lijst</span><br><div class='box'><button onclick='requestSynched(\"receive\", \"msgList\", undefined, this)'>Refresh</button></div>").c_str();
  createHtmlTemplates();

  // Hardware UART1 configuratie
  Serial1.begin(myCfg.baud, SERIAL_8N1, UART1_RX, UART1_TX);

  // CHECK VOOR SAFE MODE (BOOT knop ingedrukt tijdens start)
  delay(100);
  WiFi.mode(WIFI_AP);
  if (digitalRead(BOOT_BUTTON_PIN) == LOW) {
    safeModeActive = true;
    myCfg.ssid = "C3-SAFE-MODE";
    myCfg.pass = "12345678";
    WiFi.softAP(myCfg.ssid, myCfg.pass);
    addToLog("!!! SAFE MODE ACTIEF !!!");
    addToLog("Ga naar 192.168.4.1 en verbind met 'C3-SAFE-MODE' (WW: 12345678)");
    Serial.println("Ga naar 192.168.4.1 en verbind met 'C3-SAFE-MODE' (WW: 12345678)");
  } else {
    if (!WiFi.softAP(myCfg.ssid.c_str(), myCfg.pass.c_str())) {
      addToLog("WiFi AP failed to start");
      Serial.println("WiFi AP failed to start");
    } else {
      WiFi.setTxPower(WIFI_POWER_8_5dBm);
      if (!MDNS.begin(myCfg.mdns.c_str())) {
        addToLog("WiFi available, but mDNS failed to start");
        Serial.println("WiFi available, but mDNS failed to start");
      } else {
        String mdnsStatus = "mDNS available! Browser: http://" + myCfg.mdns + ".local";
        addToLog(mdnsStatus);
        Serial.println(mdnsStatus);
      }
    }
  }

  ws.onEvent(onWsEvent);
  server.addHandler(&ws);

  // Routes
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    handleRoot(request);
  });
  server.on("/savecfg", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (request->hasParam("s", true)) {
      myCfg.ssid = request->getParam("s", true)->value(); // Lees ssid van formulier
    }
    String passFromForm = ""; // Default value to indicate unchanged password
    if (request->hasParam("p", true)) {
      passFromForm = request->getParam("p", true)->value(); // Lees password van formulier
    }
    if (passFromForm.length() > 0) {
      // Als het wachtwoord veld ongewijzigd is (placeholder), behoud dan het oude wachtwoord
      Serial.println("Wachtwoord ongewijzigd, behoud huidig wachtwoord.");
    } else {
       myCfg.pass = passFromForm; // Lees password van formulier
    }
    if (request->hasParam("m", true)) {
      myCfg.mdns = request->getParam("m", true)->value(); // Lees mDNS van formulier
    }
    String baudAsString = ""; // Default value to indicate unchanged baudrate
    if (request->hasParam("b", true)) {
      baudAsString = request->getParam("b", true)->value(); // Lees baudrate van formulier
    }
    myCfg.baud = baudAsString.toInt(); // Converteer naar integer
    if (request->hasParam("parity_group", true)) {
      myCfg.parity = request->getParam("parity_group", true)->value().c_str(); // Lees parity_group van formulier
    }
    if (request->hasParam("stopBits_group", true)) {
      myCfg.stopBits = request->getParam("stopBits_group", true)->value().c_str(); // Lees stopBits_group van formulier
    }
    if (request->hasParam("dataBits_group", true)) {
      myCfg.dataBits = request->getParam("dataBits_group", true)->value().c_str(); // Lees dataBits_group van formulier
    }
    Serial.println("parityBits van portaal: " + String(myCfg.parity.c_str()));
    Serial.println("stopBits van portaal: " + String(myCfg.stopBits.c_str()));
    Serial.println("dataBits van portaal: " + String(myCfg.dataBits.c_str()));
    safeModeActive = false; // Zet safe mode uit bij opslaan van nieuwe config

    saveToFlash();
    createHtmlTemplates();
    addToLog("Nieuwe configuratie opgeslagen. Herstarten...");
    Serial.println("Nieuwe configuratie opgeslagen. Herstarten...");
    Serial1.begin(myCfg.baud, SERIAL_8N1, UART1_RX, UART1_TX);
    delay(2000);
    request->redirect("/");
    UiCommand cmd{};
    cmd.type = UI_COMMAND_RESTART;
    if (xQueueSend(uiCommandQueue, &cmd, 0) != pdPASS) {
      request->send(503, "text/plain", "Host busy, retry later.");
    }
  });
  server.on("/getclock", HTTP_GET, [](AsyncWebServerRequest *request) {
    std::string localOutput;
    localOutput.reserve(8192);
    // Obtain proper clock face based on system time
    struct tm now_ts;
    getLocalTime(&now_ts);
    int y = now_ts.tm_year + 1900;
    int m = now_ts.tm_mon + 1;
    int d = now_ts.tm_mday;
    int wallClockHour = now_ts.tm_hour;
    int wallClockMinute = now_ts.tm_min;
    int wallClockSecond = now_ts.tm_sec;
 
    // Formatteer de huidige tijd zodat de picker deze als 'default' herkent
    String datum = fmt::format("{:04d}-{:02d}-{:02d}", y, m, d).c_str();
    String tijd = fmt::format("{:02d}:{:02d}", wallClockHour, wallClockMinute).c_str();
    String htmlGetTimeDateForm = R"rawliteral(
<div class='container'><div class='box'>
  <h3>⏰ Klok Instellingen</h3>
    <form action='/setclock' method='POST'>
    Kies datum & tijd: <br><br>
      <input type="date" id="date" required placeholder='")rawliteral" + datum + R"rawliteral('>
      <span>@</span>
      <input type="time" id="time" step="60" required placeholder='")rawliteral" + tijd + R"rawliteral('>
    <input id='dt' name="dt" type="hidden">
    <br><br><button type='submit' class='btn' value='Opslaan'></button></form>
<script>
  function updateDT() {
      const d = document.getElementById("date").value;   // yyyy-mm-dd
      const t = document.getElementById("time").value;   // hh:mm
      if (d && t) {
          const iso = `${d}T${t}`;
          document.getElementById("dt").value = iso;
      }
  }
  document.getElementById("date").addEventListener("input", updateDT);
  document.getElementById("time").addEventListener("input", updateDT);
</script>
    </div><div class='box'><button onclick="window.location='/'">Hoofdmenu</button></div>)rawliteral";
    
    fmt::format_to(std::back_inserter(localOutput), "{}{}{}{}{}{}{}", htmlHeaderString, htmlCSS, htmlSafeModeHeader, htmlGetTimeDateForm, htmlUartSend, htmlLog, htmlJavascriptFunction);
    sendHtmlResponse(request, std::move(localOutput));
  });
  server.on("/setclock", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (request->hasParam("dt", true)) {
      String dt = request->getParam("dt", true)->value(); // Voorbeeld: "2023-10-27T14:30"
      // We gebruiken .substring of sscanf om de string te ontleden
      // Formaat: 0123 4 56 7 89 0 12 3 45
      //          YYYY - MM - DD T HH : MM
      int j   = dt.substring(0, 4).toInt();
      int m   = dt.substring(5, 7).toInt();
      int d   = dt.substring(8, 10).toInt();
      int hh  = dt.substring(11, 13).toInt();
      int mm  = dt.substring(14, 16).toInt();

      // 1. Update RTC
      if (myCfg.hasRTC == "1") {
        rtc.adjust(DateTime(j, m, d, hh, mm, 0));
        // 2. Update Systeemklok
        setSystemTimeFromRTC();

      } else {
        // Systeemtijd bijwerken, maar deze zal verloren gaan bij herstart
        struct tm t;
        t.tm_year = j - 1900;   // years since 1900
        t.tm_mon  = m - 1;      // 0–11
        t.tm_mday = d;          // 1–31
        t.tm_hour = hh;         // 0–23
        t.tm_min  = mm;         // 0–59
        t.tm_sec  = 0;
        t.tm_isdst = -1;  // auto-detect DST

        struct timeval tv;
        tv.tv_sec = mktime(&t);
        tv.tv_usec = 0; 
        settimeofday(&tv, nullptr); // timeLib allows this
      }
      addToLog("Klok bijgewerkt naar: " + dt);
      Serial.println("Klok bijgewerkt naar: " + dt);
      request->redirect("/getclock");
    } else {
      addToLog("Foutieve klok parameters ontvangen.");
      Serial.println("Foutieve klok parameters ontvangen.");
      request->redirect("/");
    }
  });
  server.on("/device", HTTP_GET, [](AsyncWebServerRequest *request) {
    std::string localOutput;
    localOutput.reserve(8192);
    fmt::format_to(std::back_inserter(localOutput), "{}{}{}{}{}{}{}", htmlHeaderString, htmlCSS, htmlSafeModeHeader, htmlWifiConfig, htmlUartSend, htmlLog, htmlJavascriptFunction);
    sendHtmlResponse(request, std::move(localOutput));
  });

  server.onNotFound([](AsyncWebServerRequest *request){
    Serial.printf(
        "NOT FOUND: %s\n",
        request->url().c_str());

    request->send(404, "text/plain", "Not found");
  });

  // Better serve favicon as static
  server.serveStatic("/favicon.ico",
                   LittleFS,
                   "/favicon.ico");

  server.begin();
};

// --- MAIN LOOP ---
void loop() {
  delay(10);
  serviceLogUpdates();
  // UART1 naar WEB/USB
  if (xQueueReceive(uiCommandQueue, &loopCmd, 0) == pdTRUE) {
    switch (loopCmd.type) {
      case UI_COMMAND_RECEIVE: {
        if (xSemaphoreTake(htmlNavtexMessageListMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          // We have to clear the receive buffer
          textBlock.clear();
          // Next, we require the receive buffer with $S
          sendWsClientMessage("msgList", "<ul class='tabular-list'><li><article><h4>Resultaten Onderweg...</h4></li></ul>", loopCmd.clientId);
          // Allow the device to respond
          addToLog("<b>WEB-OUT:</b> Fetching Navtex Messages");
          bool rewriteHtmlNavtexMessageList = readNavtexText(textBlock);
          delay(1);
          if (rewriteHtmlNavtexMessageList) {
            addToLog("<b>RECEIVE:</b>Refresh Navtex message list.");
            createNavtexMessageDisplayList(htmlNavtexMessageList, myCfg.stationCodeToFilter[0], myCfg.subjectIndicatorToFilter[0]);
          }
          // Push Message List to Websockets
          sendWsClientResponse("msgList", htmlNavtexMessageList.c_str(), loopCmd.requestId, loopCmd.clientId);
          xSemaphoreGive(htmlNavtexMessageListMutex);

        } else {
          sendWsClientResponse("msgList", "Vorige taak nog bezig, probeer later opnieuw.", loopCmd.requestId, loopCmd.clientId);
          addToLog("<b>RECEIVE:</b> Previous task pending, retry later.");
        }
        break;
      }
      case UI_COMMAND_FILTER: {
        // We are called from websocket: Update myCfg but check for new values first
        char originalSettings[4]; // Expected length including null terminator
        snprintf(originalSettings, sizeof(originalSettings), "%c|%c", myCfg.stationCodeToFilter[0], myCfg.subjectIndicatorToFilter[0]);
        Serial.printf("Originele setting: %s\n", originalSettings);
        if (strlen(loopCmd.payload) == 3) {
          std::string thisHtmlNavtexMessageList; // Each client will receive his filtered list
          sendWsClientMessage("filterFace", loopCmd.payload, loopCmd.clientId);
          Serial.printf("Nieuwe settings: %s verzonden\n", loopCmd.payload);
          // will have to update elementId: 'filterFace'
          delay(1);
          createNavtexMessageDisplayList(thisHtmlNavtexMessageList, loopCmd.payload[0], loopCmd.payload[2]);
          delay(1);
          // Push Message list to client Websocket
          sendWsClientResponse("msgList", thisHtmlNavtexMessageList, loopCmd.requestId, loopCmd.clientId);
        } else {
          Serial.println("Oude filtersettings behouden");
        }
        break;
      }
      case UI_COMMAND_GETTIME: {
        // Implementation for getting time command
        const std::string currentTimeMillisString = ([&]() { struct timeval tv{}; gettimeofday(&tv, nullptr); return std::to_string(static_cast<long long>(tv.tv_sec) * 1000LL + tv.tv_usec / 1000); })();
        strlcpy(loopCmd.payload, currentTimeMillisString.c_str(), sizeof(loopCmd.payload));
        sendWsClientResponse("gettime", loopCmd.payload, loopCmd.requestId, loopCmd.clientId);
        break;
      }
      case UI_COMMAND_WRITE: {
        if (xSemaphoreTake(htmlNavtexMessageListMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          // We have to clear the text block
          textBlock.clear();
          addToLog("<b>WEB-OUT:</b> Sending UART command " + String(loopCmd.payload));
          Serial1.println(loopCmd.payload);
          functionEnteredTime = millis();
          if (!Serial1.available()) {
            Serial.println("Engaging data ready");
            while (!Serial1.available()) {
              if (millis() - functionEnteredTime > 10000) { // 10 seconds timeout
                Serial.println("Timeout waiting for data on Serial1.");
                addToLog("<b>UART:</b> Timeout waiting for Navtex response.");
                break;
              }
            }
          }
          readUntilSequence(Serial1, textBlock);
          std::string responseText = escapeThisHtml(textBlock);
          sendWsClientResponse("writeResult", responseText.c_str(), loopCmd.requestId, loopCmd.clientId);
          xSemaphoreGive(htmlNavtexMessageListMutex);
        } else {
          sendWsClientResponse("writeResult", "Vorige taak nog bezig, probeer later opnieuw.", loopCmd.requestId, loopCmd.clientId);
          addToLog("<b>RECEIVE:</b> Previous task pending, retry later.");
        }
        break;
      }
      case UI_COMMAND_RESTART: {
        // Herstart logica kan hier worden toegevoegd als dat nodig is
        delay(10);

        ESP.restart();
        break;
      }
    }
  }
  const unsigned long now = millis();
  // Check if we need to update the clock face
  if (now - timeWallClockCasted >= CLOCK_PUSH_INTERVAL_MS) {
    timeWallClockCasted = now;
    // Cast wallClock but only if needed (each minute)
    globalWallClock = castWallClockTime(); // Update global variable with current time and clock emoji
    // clock will be updated from browser side, so no need to push it from here
    //sendWsMessage("clockFace", globalWallClock.c_str());
  }
  if (now - timeBMERead >= BME_READ_INTERVAL_MS) {
    timeBMERead = now;
    // Read out BME but only if needed (each 5 minutes)
    if (myCfg.hasBME == "1") {
      ReadBME280();
    }
  }
  // Dubbele functionaliteit op BOOT knop: korte druk voor herstart, lange druk voor safe mode toggle
  buttonState = digitalRead(BOOT_BUTTON_PIN);
  if (buttonState == LOW && !isPressing) {
    buttonPressedTime = millis();
    isPressing = true;
  }
  // Knop wordt vastgehouden: check voor lange druk
  if (buttonState == LOW && isPressing) {
    if(millis() - buttonPressedTime >= LONG_PRESS_TIME) {
      Serial.println("Herstart! Houd ingedrukt voor Bootloader.");
      addToLog("Herstart! Houd ingedrukt voor Bootloader.");
      delay(500);
      ESP.restart(); // De chip herstart nu
    }
  }
  // Knop wordt lostgelaten: check voor korte druk
  if (buttonState == HIGH && isPressing) {
    unsigned long holdDuration = millis() - buttonPressedTime;
    if (holdDuration < LONG_PRESS_TIME) {
      systemConfig(); // Korte druk: configuratieScherm tonen
    }
    isPressing = false;
  }
  ws.cleanupClients();
}
