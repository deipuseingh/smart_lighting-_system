#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>

// --- Configuration ---
const int LED_PIN_A = 4;    // LED A (for Evening/Night/PIR)
const int LED_PIN_B = 0;    // LED B (for Night only)
const int LDR_PIN = 36;     // LDR connected to Analog Pin 36 (GPIO 36)
const int PIR_PIN = 27;     // PIR Sensor connected to Digital Pin 27


// Wi-Fi Access Point (AP) Configuration
const char *ssid = "SmartLightingAP";
const char *password = "12345678";
IPAddress apIP(192, 168, 4, 1);

// Thresholds for Hysteresis
const int LIGHT_THRESHOLD_EVENING = 180; // LDR reading below this is "Evening"
const int LIGHT_THRESHOLD_NIGHT = 130;       // LDR reading below this is "Night"
const int LIGHT_HYSTERESIS = 40;             // Buffer zone to prevent rapid toggling (e.g., 30 units)

const unsigned long PIR_TIMEOUT_MS = 10000; // 10 seconds of no movement before dimming
const int NUM_LDR_READINGS = 10;            // Number of readings for averaging

// --- State Variables and Objects ---
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");

long lastMotionTime = 0;
String currentLightLevel = "DAY";
int ledAState = LOW;
int ledBState = LOW;

// --- NEW MANUAL OVERRIDE STATE ---
bool manualOverride = false;
int manualLedState = LOW; // State to hold (HIGH/LOW) when manualOverride is true

// Flag to track if the state has changed and needs pushing
bool stateChanged = true;

// --- Helper Functions ---

// Function to take multiple readings and return an average for smoothing
int readSmoothedLDR() {
    long sum = 0;
    for (int i = 0; i < NUM_LDR_READINGS; i++) {
        sum += analogRead(LDR_PIN);
        // Small delay to allow ADC stabilization (optional but recommended)
        delay(1);
    }
    return sum / NUM_LDR_READINGS;
}


// Updated function to check ambient light using Hysteresis
String checkAmbientLight() {
    int ldrValue = readSmoothedLDR(); // Use the smoothed value
    String nextLightLevel = currentLightLevel; // Assume current state is stable

    if (currentLightLevel == "DAY") {
        // Drop well below Evening threshold to switch to EVENING
        if (ldrValue < LIGHT_THRESHOLD_EVENING - LIGHT_HYSTERESIS) {
            nextLightLevel = "EVENING";
        }
    }
    else if (currentLightLevel == "EVENING") {
        // Rise well above Evening threshold to switch back to DAY
        if (ldrValue > LIGHT_THRESHOLD_EVENING + LIGHT_HYSTERESIS) {
            nextLightLevel = "DAY";
        }
        // Drop below Night threshold to switch to NIGHT
        else if (ldrValue < LIGHT_THRESHOLD_NIGHT) {
            nextLightLevel = "NIGHT";
        }
    }
    else if (currentLightLevel == "NIGHT") {
        // Rise well above Night threshold to switch back to EVENING
        if (ldrValue > LIGHT_THRESHOLD_NIGHT + LIGHT_HYSTERESIS) {
            nextLightLevel = "EVENING";
        }
    }

    return nextLightLevel;
}

// Applies the control logic to the LEDs
void updateLightingLogic() {
    int oldLedAState = ledAState;
    int oldLedBState = ledBState;
    String oldLightLevel = currentLightLevel;

    // --- MANUAL OVERRIDE CHECK ---
    if (manualOverride) {
        ledAState = manualLedState;
        ledBState = manualLedState;
    }
    // --- AUTOMATIC MODE LOGIC ---
    else {
        // Use the new stable light level check
        currentLightLevel = checkAmbientLight();
        bool isMovement = digitalRead(PIR_PIN) == HIGH;

        // 1. Handle Movement Detection
        if (isMovement) {
            lastMotionTime = millis();
        }
        bool isRecentMovement = (millis() - lastMotionTime) < PIR_TIMEOUT_MS;

        if (currentLightLevel == "DAY") {
            ledAState = LOW;
            ledBState = LOW;
        }
        else if (currentLightLevel == "EVENING") {
            // Evening mode: LED A ON (dim/base light), LED B OFF
            ledAState = HIGH;
            ledBState = LOW;
        }
        else if (currentLightLevel == "NIGHT") {
            // Night mode always has LED A ON
            ledAState = HIGH;

            // In Night mode, LED B comes ON only with recent movement
            if (isRecentMovement) {
                ledBState = HIGH; // Bright mode (A + B)
            } else {
                ledBState = LOW;  // Dim mode (A only)
            }
        }
    } // End of Automatic Mode Logic

    // Check if any state changed
    if (oldLedAState != ledAState || oldLedBState != ledBState || oldLightLevel != currentLightLevel) {
        stateChanged = true;
    }

    // Apply the states to the physical pins
    digitalWrite(LED_PIN_A, ledAState);
    digitalWrite(LED_PIN_B, ledBState);
}


// Function to create and send the JSON status update
void notifyClients() {
    StaticJsonDocument<256> doc;

    // System Status
    doc["mode"] = manualOverride ? "MANUAL" : "AUTO";
    doc["level"] = currentLightLevel;
    doc["ldr"] = readSmoothedLDR();
    doc["pir"] = digitalRead(PIR_PIN) == HIGH ? "DETECTED" : "None";
    doc["motion_sec"] = (millis() - lastMotionTime) / 1000;

    // LED States
    doc["ledA"] = ledAState == HIGH ? "ON" : "OFF";
    doc["ledB"] = ledBState == HIGH ? "ON" : "OFF";

    // Serialize and send the JSON over the WebSocket
    String jsonString;
    serializeJson(doc, jsonString);
    ws.textAll(jsonString);
}


// WebSocket event handler
void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
    if (type == WS_EVT_CONNECT) {
        Serial.printf("WebSocket client #%u connected from %s\n", client->id(), client->remoteIP().toString().c_str());
        // Send the current status immediately to the new client
        notifyClients();
    } else if (type == WS_EVT_DISCONNECT) {
        Serial.printf("WebSocket client #%u disconnected\n", client->id());
    } else if (type == WS_EVT_DATA) {
        // --- Handle incoming client messages (Manual Command) ---
        StaticJsonDocument<64> doc;
        DeserializationError error = deserializeJson(doc, (const char*)data);

        if (error) {
            Serial.print("deserializeJson() failed: ");
            Serial.println(error.c_str());
            return;
        }

        const char* command = doc["command"];
        const char* value = doc["value"];

        if (command && strcmp(command, "MANUAL_CONTROL") == 0) {
            manualOverride = true; // Enter manual mode

            if (value && strcmp(value, "ON") == 0) {
                manualLedState = HIGH;
                Serial.println("Manual Lights ON");
            } else if (value && strcmp(value, "OFF") == 0) {
                manualLedState = LOW;
                Serial.println("Manual Lights OFF");
            } else if (value && strcmp(value, "AUTO") == 0) {
                manualOverride = false; // Exit manual mode
                Serial.println("Switching to Automatic Mode");
            }
            stateChanged = true; // Force status update to clients
        }
    }
}

// --- HTML Content for the Web Page (Updated for Manual Control) ---
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>💡 Smart Lighting Status</title>
    <style>
        :root {
            --bg-color: #1a1a2e;
            --card-color: #2c2c54;
            --text-color: #e0e0e0;
            --primary-color: #00bcd4; /* Cyan */
            --on-color: #4caf50; /* Green */
            --off-color: #f44336; /* Red */
            --motion-color: #ff9800; /* Orange */
            --button-bg: #4a4a70;
        }
        
        body { 
            font-family: 'Segoe UI', Tahoma, Geneva, Verdana, sans-serif; 
            margin: 0; 
            padding: 20px; 
            background-color: var(--bg-color); 
            color: var(--text-color);
            display: flex;
            flex-direction: column;
            align-items: center;
        }
        
        h1 { 
            color: var(--primary-color); 
            margin-bottom: 30px; 
            text-align: center;
        }
        
        .container {
            display: flex;
            flex-wrap: wrap;
            gap: 20px;
            max-width: 900px;
            width: 100%;
        }

        .status-card { 
            flex: 1 1 400px; /* Allow cards to grow/shrink, minimum width 400px */
            padding: 20px; 
            border-radius: 12px; 
            background: var(--card-color); 
            box-shadow: 0 4px 8px rgba(0, 0, 0, 0.3);
        }
        
        h2 {
            border-bottom: 2px solid var(--primary-color);
            padding-bottom: 10px;
            margin-top: 0;
        }
        
        .status-item {
            display: flex;
            justify-content: space-between;
            align-items: center;
            padding: 10px 0;
            border-bottom: 1px dashed #4a4a70;
        }
        
        .status-item:last-child {
            border-bottom: none;
        }

        .label {
            font-weight: 600;
            color: var(--primary-color);
        }

        .value {
            font-weight: bold;
            font-size: 1.1em;
        }

        .indicator {
            display: inline-block;
            width: 10px;
            height: 10px;
            border-radius: 50%;
            margin-right: 8px;
        }

        .on .indicator { background-color: var(--on-color); }
        .off .indicator { background-color: var(--off-color); }
        .on, .off { display: flex; align-items: center; }

        #pirStatus.DETECTED { color: var(--motion-color); }
        #pirStatus.None { color: var(--text-color); }
        #ldrValue { font-size: 0.9em; color: #a0a0c0; }
        #modeStatus.MANUAL { color: #ffff00; } /* Yellow for Manual mode */

        /* Manual Control Styling */
        .manual-controls {
            display: flex;
            gap: 15px;
            margin-top: 20px;
            padding-top: 10px;
            border-top: 1px solid #4a4a70;
        }

        .control-button {
            padding: 10px 15px;
            border: none;
            border-radius: 8px;
            font-weight: bold;
            cursor: pointer;
            transition: background-color 0.2s, transform 0.1s;
            flex-grow: 1;
        }

        #btnOn { background-color: var(--on-color); color: var(--card-color); }
        #btnOff { background-color: var(--off-color); color: var(--card-color); }
        #btnAuto { background-color: var(--button-bg); color: var(--text-color); }

        .control-button:hover {
            transform: scale(1.02);
            box-shadow: 0 0 10px rgba(0, 0, 0, 0.5);
        }
        .control-button:active {
            transform: scale(0.98);
        }

        @media (max-width: 600px) {
            .container {
                flex-direction: column;
            }
            .manual-controls {
                flex-direction: column;
            }
        }

    </style>
</head>
<body>
    <h1>Smart Lighting Controller (Live Status)</h1>
    <div class="container">
        
        <div class="status-card">
            <h2>Ambient Conditions 🌥️</h2>
            <div class="status-item">
                <span class="label">Operating Mode:</span>
                <span id="modeStatus" class="value">Connecting...</span>
            </div>
            <div class="status-item">
                <span class="label">Ambient Light Level:</span>
                <span id="lightLevel" class="value">Connecting...</span>
            </div>
            <div class="status-item">
                <span class="label">LDR Value:</span>
                <span id="ldrValue" class="value"></span>
            </div>
            <div class="status-item">
                <span class="label">PIR Motion:</span>
                <span id="pirStatus" class="value">Connecting...</span>
            </div>
            <div class="status-item">
                <span class="label">Last Motion:</span>
                <span id="motionTime" class="value"></span><span class="value">s ago</span>
            </div>
        </div>

        <div class="status-card">
            <h2>LED Control Status ✨</h2>
            <div class="status-item">
                <span class="label">Bulb A (Base/Evening):</span>
                <span id="ledAStatus" class="value">Connecting...</span>
            </div>
            <div class="status-item">
                <span class="label">Bulb B (Bright/PIR):</span>
                <span id="ledBStatus" class="value">Connecting...</span>
            </div>

                <h3>Manual Override</h3>
                <div class="manual-controls">
                    <button id="btnOn" class="control-button">TURN ON</button>
                    <button id="btnOff" class="control-button">TURN OFF</button>
                    <button id="btnAuto" class="control-button">AUTO MODE</button>
                </div>
        </div>
    </div>

    <script>
        var gateway = `ws://${window.location.hostname}/ws`;
        var websocket;

        window.addEventListener('load', onLoad);

        function onLoad() {
            initWebSocket();
            initButtons();
        }

        function initWebSocket() {
            console.log('Trying to open a WebSocket connection...');
            websocket = new WebSocket(gateway);
            websocket.onopen      = onOpen;
            websocket.onclose     = onClose;
            websocket.onmessage = onMessage; 
        }

        function onOpen(event) {
            console.log('Connection opened');
        }

        function onClose(event) {
            console.log('Connection closed. Retrying in 5 seconds...');
            setTimeout(initWebSocket, 5000); 
        }
        
        // Function to set up button event listeners
        function initButtons() {
            document.getElementById('btnOn').addEventListener('click', function() { sendManualCommand("ON"); });
            document.getElementById('btnOff').addEventListener('click', function() { sendManualCommand("OFF"); });
            document.getElementById('btnAuto').addEventListener('click', function() { sendManualCommand("AUTO"); });
        }

        // Function to send command over WebSocket
        function sendManualCommand(value) {
            if (websocket.readyState === WebSocket.OPEN) {
                var jsonPayload = JSON.stringify({
                    command: "MANUAL_CONTROL",
                    value: value
                });
                websocket.send(jsonPayload);
                console.log("Sent command: " + value);
            } else {
                console.log("WebSocket not open. Cannot send command.");
            }
        }


        // --- Core Update Function ---
        function onMessage(event) {
            var data = JSON.parse(event.data);
            
            // 1. Update System Status
            document.getElementById('modeStatus').innerHTML = data.mode;
            document.getElementById('modeStatus').className = 'value ' + data.mode;
            document.getElementById('lightLevel').innerHTML = data.level;
            document.getElementById('ldrValue').innerHTML = data.ldr;
            
            var pirElement = document.getElementById('pirStatus');
            pirElement.innerHTML = data.pir;
            pirElement.className = 'value ' + data.pir; // Apply class for color change
            
            document.getElementById('motionTime').innerHTML = data.motion_sec;
            
            // 2. Update LED Status (A)
            updateLedStatus('ledAStatus', data.ledA);

            // 3. Update LED Status (B)
            updateLedStatus('ledBStatus', data.ledB);
        }

        function updateLedStatus(id, state) {
            var ledElement = document.getElementById(id);
            ledElement.innerHTML = `<span class="indicator"></span>${state}`;
            ledElement.className = 'value ' + state.toLowerCase();
        }

    </script>
</body>
</html>
)rawliteral";


// --- Arduino Core Functions ---

void setup() {
    Serial.begin(115200);

    // Pin Setup
    pinMode(LED_PIN_A, OUTPUT);
    pinMode(LED_PIN_B, OUTPUT);
    pinMode(PIR_PIN, INPUT_PULLDOWN);
    digitalWrite(LED_PIN_A, LOW);
    digitalWrite(LED_PIN_B, LOW);

    // Wi-Fi AP Setup
    WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
    WiFi.softAP(ssid, password);
    Serial.print("AP IP Address: ");
    Serial.println(WiFi.softAPIP());

    // 1. WebSocket Setup
    ws.onEvent(onWsEvent);
    server.addHandler(&ws);

    // 2. HTTP Server Setup
    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
        request->send_P(200, "text/html", INDEX_HTML);
    });

    server.begin();
}

void loop() {
    // 1. Run the core lighting logic
    updateLightingLogic();
    
    // 2. Push update only if state changed OR if a periodic time has elapsed
    static unsigned long lastPushTime = 0;
    const unsigned long UPDATE_INTERVAL_MS = 1000; // Update every 1 second

    // Push if the LED/Light Level state changed OR if 1 second has passed.
    if (stateChanged || (millis() - lastPushTime > UPDATE_INTERVAL_MS)) {
        notifyClients();
        stateChanged = false; // Reset the flag
        lastPushTime = millis();
    }
    
    // 3. Clean up disconnected WebSocket clients
    ws.cleanupClients();
    
    // Keep the small delay
    delay(50);
}