#include <ESP8266WiFi.h>
#include <PubSubClient.h> // https://www.arduinolibraries.info/libraries/pub-sub-client
#include <WiFiClient.h>
#include <ESP8266WebServer.h>
#include <DNSServer.h>
#include <EEPROM.h>

#define SSID_NAME ""              // fallback - will be overridden by EEPROM config if configured
#define SSID_PASSWORD ""       // fallback

#define MQTT_BROKER "smartnest.cz"       // Broker host
#define MQTT_PORT 1883                   // Broker port
#define MQTT_USERNAME ""         // Username from Smartnest
#define MQTT_PASSWORD ""     // Password from Smartnest (or API key)
#define MQTT_CLIENT_DOORBELL ""  // Device Id from smartnest (doorbell)
#define MQTT_CLIENT_SWITCH ""    // Device Id from smartnest (switch)
#define FIRMWARE_VERSION "Doorbell_Switch" // Custom name for this program

// -------------------- WEB / CONFIG  --------------------
#define AP_SSID       "Smart-Device-Setup"
#define AP_PASSWORD       "password"

ESP8266WebServer server(80);
DNSServer dnsServer;

WiFiClient espClient;
PubSubClient client(espClient);

// -------------------- HARDWARE PINS  --------------------
int bellPin = 5;       // original
bool bellTriggered = false;
unsigned long bellReportSend = 5;
int wifiLed = 2;
int mainLED = 16;
int switchPin = 4;       // original

// -------------------- STATE & HISTORY --------------------
const int HISTORY_SIZE = 20;
String eventHistory[HISTORY_SIZE];
int historyIndex = 0;

const int LOG_BUFFER_SIZE = 30;
String logBuffer[LOG_BUFFER_SIZE];
int logIndex = 0;

// -------------------- EEPROM CONFIG STRUCT -------------------
struct Configuration {
  char magic[8]; // identifier
  char ssid[33];
  char password[65];
  char web_user[33];
  char web_pass[33];
  bool wifiLedEnabled;
  int  autoLockTime; // not used for switch, but keep for compatibility
} config;

// -------------------- FORWARD DECLARATIONS --------------------
void startWifi();       
void startMqtt();       
void sendBellReport();
void checkBell();
void checkMqtt();
int splitTopic(char* topic, char* tokens[], int tokensNumber);
void mqtt_callback(char* topic, byte* payload, unsigned int length);
void sendToBroker(const char* topic, const char* message, const char* clientId);

void turnOff();
void turnOn();

void setupCommonServerHandlers();
void startAPMode();
void startNormalMode();

void SPrint(String message);
void SPrintln(String message);
void saveConfig();
void loadConfig();
void factoryReset();
void addHistoryEvent(String event);
void handleHeartbeat();
void handleButton(); 

// small helpers
void publishStatus(const char* subTopic, const char* message);

// -------------------- SETUP --------------------
void setup() {
  // pinMode initializations
  pinMode(bellPin, INPUT);
  pinMode(switchPin, OUTPUT);
  pinMode(wifiLed, OUTPUT);
  pinMode(mainLED, OUTPUT);

  // safe defaults for switch 
  digitalWrite(switchPin, HIGH);
  digitalWrite(wifiLed, LOW);
  digitalWrite(mainLED, LOW);

  Serial.begin(115200);
  SPrintln("\nBooting Merged Smart Device...");

  EEPROM.begin(sizeof(Configuration));
  loadConfig();

  // start WiFi: try stored config first
  WiFi.mode(WIFI_STA);
  if (String(config.ssid) != "") {
    WiFi.begin(config.ssid, config.password);
    SPrint("Connecting to WiFi (stored creds)");
  } else {
    // fallback to compile-time SSID if nothing in EEPROM
    WiFi.begin(SSID_NAME, SSID_PASSWORD);
    SPrint("Connecting to WiFi (fallback creds)");
  }

  unsigned long connectStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - connectStart < 15000) {
    digitalWrite(wifiLed, !digitalRead(wifiLed));
    delay(250);
    SPrint(".");
  }

  if (WiFi.status() != WL_CONNECTED) {
    SPrintln("\nFailed to connect. Starting AP mode.");
    addHistoryEvent("Started AP Mode (no WiFi)");
    startAPMode();
  } else {
    SPrintln("\nWiFi connected!");
    SPrint("IP Address: ");
    SPrintln(WiFi.localIP().toString());
    startNormalMode();
  }

  // set MQTT callback (client object already declared)
  client.setServer(MQTT_BROKER, MQTT_PORT);
  client.setCallback(mqtt_callback);
}

// -------------------- LOOP --------------------
void loop() {
  // For AP mode DNS processing
  if (WiFi.getMode() == WIFI_AP) {
    dnsServer.processNextRequest();
  } else {
    // MQTT reconnect & client loop
    if (WiFi.status() == WL_CONNECTED) {
      if (!client.connected()) {
        delay(10); // small delay before reconnect attempts
        startMqtt();
      } else {
        client.loop();
      }
    }
  }

 
  checkBell();
  checkMqtt(); // will call startMqtt() if needed

  
  static unsigned long lastMainLEDBlink = 0;
  if (millis() - lastMainLEDBlink >= 3000) {
    digitalWrite(mainLED, !digitalRead(mainLED));
    lastMainLEDBlink = millis();
  }

  // handle web clients (server always started in AP or STA mode)
  server.handleClient();

  // heartbeat LED
  handleHeartbeat();

  yield();
}

// -------------------- LOG HELPERS & EEPROM --------------------
void SPrint(String message) {
  Serial.print(message);
  if (logBuffer[logIndex].length() < 2000) { logBuffer[logIndex] += message; }
}

void SPrintln(String message) {
  Serial.println(message);
  if (logBuffer[logIndex].length() < 2000) { logBuffer[logIndex] += message; }
  logIndex = (logIndex + 1) % LOG_BUFFER_SIZE;
  logBuffer[logIndex] = "";
}

void loadConfig() {
  EEPROM.get(0, config);
  if (String(config.magic) != "SD-MERGE") {
    SPrintln("No valid config in EEPROM. Initializing defaults.");
    strcpy(config.magic, "SD-MERGE");
    strcpy(config.ssid, "");
    strcpy(config.password, "");
    strcpy(config.web_user, "admin");
    strcpy(config.web_pass, "admin");
    config.wifiLedEnabled = true;
    config.autoLockTime = 10;
    saveConfig();
  } else {
    SPrintln("Config loaded from EEPROM.");
  }
}

void saveConfig() {
  EEPROM.put(0, config);
  EEPROM.commit();
  SPrintln("Configuration saved to EEPROM.");
}

void factoryReset() {
  SPrintln("--- FACTORY RESET TRIGGERED ---");
  strcpy(config.magic, "RESET");
  EEPROM.put(0, config); EEPROM.commit();
  addHistoryEvent("Factory Reset");
  delay(200);
  ESP.restart();
}

// -------------------- COMMON SERVER HANDLERS --------------------
void setupCommonServerHandlers() {
  // scan networks
  server.on("/scan", HTTP_GET, []() {
    String json = "[";
    int n = WiFi.scanNetworks();
    for (int i = 0; i < n; ++i) {
      if (i) json += ",";
      json += "{\"ssid\":\"" + WiFi.SSID(i) + "\",\"rssi\":" + String(WiFi.RSSI(i)) + "}";
    }
    json += "]";
    server.send(200, "application/json", json);
  });
}

// -------------------- AP MODE (setup page) --------------------
void startAPMode() {
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASSWORD);
  dnsServer.start(53, "*", WiFi.softAPIP());

  setupCommonServerHandlers();

  server.on("/", HTTP_GET, []() {
    String html = R"rawliteral(<!DOCTYPE html><html><head><title>Device Setup</title><meta name="viewport" content="width=device-width, initial-scale=1"><style>body{font-family:Arial,sans-serif;background:#222;color:#eee;padding:20px}div{background:#333;padding:20px;border-radius:8px}h1{color:#0af}input{width:100%;padding:10px;margin:5px 0 15px;border-radius:4px;border:1px solid #555;background:#444;color:#eee}button{background:#0af;color:#fff;padding:12px;border:0;border-radius:4px;width:100%;cursor:pointer}.scanbtn{background:#555;margin-bottom:15px}#wifi-list a{display:block;color:#0af;padding:5px;text-decoration:none;border-bottom:1px solid #444}#wifi-list a:hover{background:#444}</style></head><body><div><h1>Device Setup</h1><form action="/save" method="post"><h3>WiFi Credentials</h3><button type="button" class="scanbtn" onclick="scanWifi()">Scan for Networks</button><div id="wifi-list"></div><label for="ssid">WiFi Network (SSID):</label><input type="text" id="ssid" name="ssid" required><label for="pass">WiFi Password:</label><input type="password" id="pass" name="pass"><h3>Web Dashboard Login</h3><label for="user">Web Username:</label><input type="text" id="user" name="user" value="admin" required><label for="webpass">Web Password:</label><input type="password" id="webpass" name="webpass" required><button type="submit">Save and Connect</button></form></div><script>function scanWifi(){document.getElementById('wifi-list').innerHTML='Scanning...';fetch('/scan').then(r=>r.json()).then(networks=>{let html='<h3>Nearby Networks:</h3>';networks.forEach(net=>{html+=`<a href="#" onclick="selectSSID('${net.ssid}')">${net.ssid} (${net.rssi}dBm)</a>`});document.getElementById('wifi-list').innerHTML=html;});}function selectSSID(ssid){document.getElementById('ssid').value=ssid;}</script></body></html>)rawliteral";
    server.send(200, "text/html", html);
  });

  server.on("/save", HTTP_POST, []() {
    strncpy(config.ssid, server.arg("ssid").c_str(), sizeof(config.ssid) - 1);
    config.ssid[sizeof(config.ssid) - 1] = '\0';
    strncpy(config.password, server.arg("pass").c_str(), sizeof(config.password) - 1);
    config.password[sizeof(config.password) - 1] = '\0';
    strncpy(config.web_user, server.arg("user").c_str(), sizeof(config.web_user) - 1);
    config.web_user[sizeof(config.web_user) - 1] = '\0';
    strncpy(config.web_pass, server.arg("webpass").c_str(), sizeof(config.web_pass) - 1);
    config.web_pass[sizeof(config.web_pass) - 1] = '\0';
    saveConfig();

    String html = R"rawliteral(<!DOCTYPE html><html><head><title>Device Setup</title><meta name="viewport" content="width=device-width, initial-scale=1"><style>body{font-family:Arial,sans-serif;background:#222;color:#eee;padding:20px;text-align:center;}div{background:#333;padding:20px;border-radius:8px}h1{color:#0af}</style></head><body><div>)rawliteral";
    html += "<h1>Connecting to WiFi...</h1></div></body></html>";
    server.send(200, "text/html", html);

    // Try to connect using saved credentials
    WiFi.mode(WIFI_STA);
    WiFi.begin(config.ssid, config.password);
    unsigned long connectStart = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - connectStart < 15000) {
      delay(500);
    }

    if (WiFi.status() == WL_CONNECTED) {
      String ip = WiFi.localIP().toString();
      SPrintln("Connected to WiFi after setup: " + ip);
      delay(1500);
      ESP.restart();
    } else {
      // If cannot connect, stay in AP mode - device will reboot after delay
      SPrintln("Failed to connect after setup.");
      delay(5000);
      ESP.restart();
    }
  });

  server.begin();
  addHistoryEvent("AP Mode started: " + String(AP_SSID));
}

// -------------------- NORMAL MODE (STA) & WEB DASHBOARD --------------------
void startNormalMode() {
  // MQTT client already has server set; callback set in setup()

  setupCommonServerHandlers();

  // Dashboard root: adapted from sample to reflect this device (switch & bell)
  server.on("/", HTTP_GET, []() {
    if (!server.authenticate(config.web_user, config.web_pass)) return server.requestAuthentication();
    String html = R"rawliteral(
    <!DOCTYPE html><html><head><title>Device Dashboard</title><meta name="viewport" content="width=device-width, initial-scale=1">
    <style>
      body{font-family:Arial,sans-serif;background:#222;color:#eee;text-align:center;padding:10px}
      .container{max-width:700px;margin:auto} h1{color:#0af}
      .grid{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin:20px 0}
      .card{background:#333;padding:15px;border-radius:8px;line-height:1.5em;min-height:70px;} .card .icon{font-size:2em}
      .status-label{font-size:1.2em;font-weight:bold;}
      button{background:#0af;color:#fff;border:0;padding:15px;border-radius:8px;font-size:1em;cursor:pointer;width:100%} button:hover{background:#08d}
      .led-btn{background:#f80;} .led-btn:hover{background:#d60;}
      .bell-btn{background:#0c0;} .bell-btn:hover{background:#0a0;}
    </style></head><body>
    <div class="container"><h1>&#128241; Device Dashboard</h1>
    <div class="grid">
      <div class="card" id="switch-card"><div class="icon">&#128268;</div><span class="status-label" id="switch-status">Unknown</span></div>
      <div class="card" id="bell-card"><div class="icon">&#128276;</div><span class="status-label" id="bell-status">No recent</span></div>
      <div class="card" id="wifi-card"><div class="icon">&#127760;</div><span class="status-label">WiFi</span><div id="wifi-details">Loading...</div></div>
      <div class="card" id="mqtt-card"><div class="icon">&#9928;</div><span class="status-label" id="mqtt-status">MQTT</span></div>
    </div>
    <div class="grid">
      <button id="switch-toggle-btn" onclick="toggleSwitch()">Toggle Switch</button>
      <button id="bell-trigger-btn" class="bell-btn" onclick="sendCmd('triggerBell')">Simulate Doorbell</button>
    </div>
    <div class="grid">
      <button id="led-toggle-btn" class="led-btn" onclick="sendCmd('toggleLed')">Toggle Status LED</button>
      <button onclick="window.location.href='/settings'" style="background:#555;">Settings &#9881;</button>
    </div></div>
    <script>
      let isSwitchOn = false, isSystemEnabled = true, isLedEnabled = true;
      function toggleSwitch() { sendCmd('toggleSwitch'); }
      function sendCmd(action){ fetch('/control',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'action='+action}).then(()=>{setTimeout(updateStatus, 300);}); }
      function updateStatus(){fetch('/status').then(r=>r.json()).then(data=>{
        // Switch Card Update
        const swCard=document.getElementById('switch-card'), swStatus=document.getElementById('switch-status'), swBtn=document.getElementById('switch-toggle-btn');
        isSwitchOn = data.switchState;
        if(isSwitchOn){ swStatus.innerHTML='ON'; swCard.style.color='#5f5'; swBtn.innerHTML='Turn OFF'; } else { swStatus.innerHTML='OFF'; swCard.style.color='#f55'; swBtn.innerHTML='Turn ON'; }

        // Doorbell Card Update
        const bellStatus=document.getElementById('bell-status');
        bellStatus.innerHTML = data.bellRecent;

        // Status LED Button Update
        const ledToggleBtn=document.getElementById('led-toggle-btn');
        isLedEnabled = data.wifiLedEnabled;
        ledToggleBtn.innerHTML = isLedEnabled ? 'Disable Status LED' : 'Enable Status LED';

        // WiFi Card Update with IP and RSSI
        const wifiCard=document.getElementById('wifi-card');
        const wifiConnected = data.wifiStatus;
        wifiCard.style.color = wifiConnected ? '#5f5' : '#f55'; // Green/Red status
        document.getElementById('wifi-details').innerHTML = wifiConnected 
          ? `IP: ${data.ipAddress}<br>RSSI: ${data.wifiRSSI} dBm` 
          : 'Disconnected';

        // MQTT Card Update with Color
        const mqttCard=document.getElementById('mqtt-card'), mqttStatus=document.getElementById('mqtt-status');
        const mqttConnected = data.mqttStatus;
        mqttCard.style.color = mqttConnected ? '#5f5' : '#f55'; // Green/Red status
        mqttStatus.innerHTML = mqttConnected ? 'Connected' : 'Disconnected';

      });}
      setInterval(updateStatus,3000);window.onload=updateStatus;
    </script></body></html>)rawliteral";
    server.send(200, "text/html", html);
  });

  // Settings page adapted
  server.on("/settings", HTTP_GET, []() {
    if (!server.authenticate(config.web_user, config.web_pass)) return server.requestAuthentication();
    String html = R"rawliteral(
    <!DOCTYPE html><html><head><title>Settings</title><meta name="viewport" content="width=device-width, initial-scale=1">
    <style>body{font-family:Arial,sans-serif;background:#222;color:#eee;text-align:center;padding:10px}.container{max-width:700px;margin:auto} h1,h3{color:#0af} button{background:#0af;color:#fff;border:0;padding:12px;border-radius:8px;width:100%;cursor:pointer} .danger-btn{background:#d43;margin-top:10px}.settings{background:#333;padding:20px;border-radius:8px;margin-top:20px;text-align:left} input[type=text],input[type=password]{width:100%;padding:8px;margin:5px 0 10px;border-radius:4px;border:1px solid #555;background:#444;color:#eee;box-sizing:border-box}.log-container{background:#111;border:1px solid #444;border-radius:8px;height:200px;overflow-y:scroll;font-family:monospace;padding:10px;text-align:left;white-space:pre-wrap;margin-top:5px;margin-bottom:15px}</style></head><body>
    <div class="container"><h1>&#9881; Settings & Maintenance</h1>
    <button onclick="window.location.href='/'" style="background:#555;">&larr; Back to Dashboard</button>
    <div class="settings"><h3>History</h3><div id="history" class="log-container" style="height:120px;"></div></div>
    <div class="settings"><h3>Serial Monitor</h3><div id="serial-log" class="log-container"></div></div>
    <div class="settings"><h3>Settings</h3><form onsubmit="sendCmd('saveSettings');return false;">
    <label>Web Username:</label><input id="web_user" name="web_user"><label>New Web Password:</label><input type="password" id="web_pass" name="web_pass" placeholder="Leave blank to keep current">
    <hr style="border-color:#444;">
    <button type="button" onclick="scanWifi()">Scan for Networks</button>
    <div id="wifi-list"></div>
    <label>WiFi SSID:</label><input id="ssid" name="ssid"><label>New WiFi Password:</label><input type="password" id="wifi_pass" name="wifi_pass" placeholder="Leave blank to keep current">
    <button type="submit">Save & Reboot</button></form>
    <button class="danger-btn" onclick="sendCmd('reset')">Factory Reset</button></div></div>
    <script>
      function sendCmd(action){
        if(action==='reset' && !confirm('Are you sure?')) return;
        let body="action="+action;
        if(action==='saveSettings'){body+="&web_user="+document.getElementById('web_user').value+"&web_pass="+document.getElementById('web_pass').value+"&ssid="+document.getElementById('ssid').value+"&wifi_pass="+document.getElementById('wifi_pass').value;}
        fetch('/control',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body}).then(()=>{if(action==='saveSettings'||action==='reset')alert('Action received. Device will reboot.');});
      }
      function loadSettings(){fetch('/status').then(r=>r.json()).then(data=>{document.getElementById('web_user').value=data.web_user;document.getElementById('ssid').value=data.ssid;let histHtml='';data.history.forEach(l=>{histHtml+=`<p>${l}</p>`});document.getElementById('history').innerHTML=histHtml;});}
      function updateSerialLog(){fetch('/serial').then(r=>r.text()).then(text=>{const logEl=document.getElementById('serial-log');logEl.innerHTML=text;logEl.scrollTop=logEl.scrollHeight;});}
      function scanWifi(){document.getElementById('wifi-list').innerHTML='Scanning...';fetch('/scan').then(r=>r.json()).then(networks=>{let html='<h3>Nearby Networks:</h3>';networks.forEach(net=>{html+=`<a href="#" onclick="selectSSID('${net.ssid}')">${net.ssid} (${net.rssi}dBm)</a>`});document.getElementById('wifi-list').innerHTML=html;});}
      function selectSSID(ssid){document.getElementById('ssid').value=ssid;}
      setInterval(updateSerialLog, 3000); window.onload=()=>{loadSettings();updateSerialLog();};
    </script></body></html>)rawliteral";
    server.send(200, "text/html", html);
  });

  // control endpoint: added 'triggerBell' action
  server.on("/control", HTTP_POST, []() {
    if (!server.authenticate(config.web_user, config.web_pass)) return server.requestAuthentication();
    String action = server.arg("action");
    if (action == "toggleSwitch") {
      // toggle using existing functions
      // determine current switch state
      bool currentlyOn = (digitalRead(switchPin) == LOW); // we used LOW for ON in original
      if (currentlyOn) turnOff(); else turnOn();
    }
    else if (action == "triggerBell") { // NEW: Handle web button press for bell
      sendBellReport();
      addHistoryEvent("Doorbell pressed (Web Sim)");
    }
    else if (action == "toggleSystem") {
      // just track as history - sample toggles systemEnabled; we keep
      // a simple placeholder: add event
      addHistoryEvent("System toggled via Web");
    }
    else if (action == "toggleLed") {
      config.wifiLedEnabled = !config.wifiLedEnabled;
      saveConfig();
      addHistoryEvent(String("LED toggled: ") + (config.wifiLedEnabled ? "ON" : "OFF"));
    }
    else if (action == "reset") {
      server.send(200, "text/plain", "OK. Resetting...");
      delay(500);
      factoryReset();
      return;
    }
    else if (action == "saveSettings") {
      strncpy(config.web_user, server.arg("web_user").c_str(), sizeof(config.web_user) - 1);
      config.web_user[sizeof(config.web_user) - 1] = '\0';
      if (server.arg("web_pass") != "") {
        strncpy(config.web_pass, server.arg("web_pass").c_str(), sizeof(config.web_pass) - 1);
        config.web_pass[sizeof(config.web_pass) - 1] = '\0';
      }
      strncpy(config.ssid, server.arg("ssid").c_str(), sizeof(config.ssid) - 1);
      config.ssid[sizeof(config.ssid) - 1] = '\0';
      if (server.arg("wifi_pass") != "") {
        strncpy(config.password, server.arg("wifi_pass").c_str(), sizeof(config.password) - 1);
        config.password[sizeof(config.password) - 1] = '\0';
      }
      saveConfig();
      server.send(200, "text/plain", "OK. Rebooting...");
      delay(500);
      ESP.restart();
      return;
    }

    server.send(200, "text/plain", "OK");
  });

  // status endpoint: improved bellRecent status extraction
  server.on("/status", HTTP_GET, []() {
    String json = "{";
    // switch state: original ON means digitalWrite LOW
    bool switchIsOn = (digitalRead(switchPin) == LOW);
    json += "\"switchState\":" + String(switchIsOn ? "true" : "false") + ",";
    json += "\"systemEnabled\":true,";
    json += "\"wifiStatus\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false") + ",";
    json += "\"wifiRSSI\":" + String(WiFi.RSSI()) + ",";
    json += "\"ipAddress\":\"" + WiFi.localIP().toString() + "\",";
    json += "\"mqttStatus\":" + String(client.connected() ? "true" : "false") + ",";
    json += "\"web_user\":\"" + String(config.web_user) + "\",";
    json += "\"ssid\":\"" + String(config.ssid) + "\",";
    json += "\"autoLockTime\":" + String(config.autoLockTime) + ",";
    json += "\"wifiLedEnabled\":" + String(config.wifiLedEnabled ? "true" : "false") + ",";
    
    // recent bell event text
    String recent = "No recent bell press";
    for (int i = 0; i < HISTORY_SIZE; i++) {
      int idx = (historyIndex - 1 - i + HISTORY_SIZE) % HISTORY_SIZE;
      // Search for "Doorbell pressed" event specifically to show recent bell status
      if (eventHistory[idx] != "" && eventHistory[idx].indexOf("Doorbell pressed") != -1) { 
        // Extracts only the timestamp part (e.g., "1234s")
        recent = "Last: " + eventHistory[idx].substring(0, eventHistory[idx].indexOf("s:")) + "s ago"; 
        break; 
      }
    }
    json += "\"bellRecent\":\"" + recent + "\",";
    
    // history array
    String h;
    for (int i = 0; i < HISTORY_SIZE; i++) {
      int idx = (historyIndex - 1 - i + HISTORY_SIZE) % HISTORY_SIZE;
      if (eventHistory[idx] != "") { if(h!="") h += ","; h += "\"" + eventHistory[idx] + "\""; }
    }
    json += "\"history\":[" + h + "]}";
    server.send(200, "application/json", json);
  });

  // serial endpoint
  server.on("/serial", HTTP_GET, []() {
    String logOutput = "";
    for (int i = 0; i < LOG_BUFFER_SIZE; i++) {
        int idx = (logIndex + i) % LOG_BUFFER_SIZE;
        if(logBuffer[idx] != "") { logOutput += logBuffer[idx] + "\n"; }
    }
    server.send(200, "text/plain", logOutput);
  });

  server.begin();
  addHistoryEvent("Started Web Dashboard");
}

// -------------------- MQTT & TOPIC HANDLERS --------------------
void startMqtt() {
  if (client.connected()) return;

  SPrintln("Connecting to MQTT...");
  if (client.connect(MQTT_CLIENT_SWITCH, MQTT_USERNAME, MQTT_PASSWORD)) {
    SPrintln("MQTT connected");
    // subscribe both device IDs (directive topics)
    char topic[128];
    sprintf(topic, "%s/#", MQTT_CLIENT_DOORBELL);
    client.subscribe(topic);
    sprintf(topic, "%s/#", MQTT_CLIENT_SWITCH);
    client.subscribe(topic);

    // publish online reports for both
    sendToBroker("report/online", "true", MQTT_CLIENT_DOORBELL);
    sendToBroker("report/online", "true", MQTT_CLIENT_SWITCH);

    // publish some reports for the switch
    sendToBroker("report/firmware", FIRMWARE_VERSION, MQTT_CLIENT_SWITCH);
    sendToBroker("report/ip", (char*)WiFi.localIP().toString().c_str(), MQTT_CLIENT_SWITCH);
    sendToBroker("report/network", (char*)WiFi.SSID().c_str(), MQTT_CLIENT_SWITCH);

    char signal[8];
    sprintf(signal, "%d", WiFi.RSSI());
    sendToBroker("report/signal", signal, MQTT_CLIENT_SWITCH);
  } else {
    SPrint("MQTT connect failed, rc=");
    SPrintln(String(client.state()));
    // wait before next attempt
    delay(2000);
  }
}

void checkMqtt() {
  if (!client.connected()) {
    startMqtt();
  }
}

int splitTopic(char* topic, char* tokens[], int tokensNumber) {
  if (!topic) return 0;
  const char s[2] = "/";
  int pos = 0;
  tokens[0] = strtok(topic, s);
  while (pos < tokensNumber - 1 && tokens[pos] != NULL) {
    pos++;
    tokens[pos] = strtok(NULL, s);
  }
  return pos;
}

// Merge of both callbacks: handles directives for both switch and doorbell
void mqtt_callback(char* topic_in, byte* payload, unsigned int length) {
  // copy topic to local buffer because we'll strtok it
  char topic[128];
  strncpy(topic, topic_in, sizeof(topic)-1);
  topic[sizeof(topic)-1] = '\0';

  Serial.print("MQTT Topic: ");
  Serial.println(topic);

  char message[length + 1];
  memcpy(message, payload, length);
  message[length] = '\0';
  Serial.print("MQTT Message: ");
  Serial.println(message);

  // parse tokens
  char* tokens[10];
  int tokenCount = splitTopic(topic, tokens, 10);
  // tokens[0] is client id normally
  if (tokenCount >= 3 && strcmp(tokens[1], "directive") == 0) {
    // if directive/powerState -> handle switch
    if (strcmp(tokens[2], "powerState") == 0) {
      if (strcmp(message, "ON") == 0) turnOn();
      else if (strcmp(message, "OFF") == 0) turnOff();
    }
    // if directive/lockedState or directive/locked... (for compatibility) treat lockedState for doorbell/similar
    if (strcmp(tokens[2], "lockedState") == 0) {
      if (strcmp(message, "false") == 0) {
        // treat 'false' as open -> turnOn
        turnOn();
      } else if (strcmp(message, "true") == 0) {
        turnOff();
      }
    }
    
  }
}

// -------------------- sendToBroker (keeps original signature/behavior) --------------------
void sendToBroker(const char* topic, const char* message, const char* clientId) {
  if (client.connected()) {
    char topicArr[150];
    sprintf(topicArr, "%s/%s", clientId, topic);
    client.publish(topicArr, message);
    SPrintln(String("Published: ") + topicArr + " -> " + message);
  } else {
    SPrintln("Cannot publish, MQTT not connected.");
  }
}

// -------------------- DEVICE FUNCTIONS  --------------------
void turnOff() {
  Serial.printf("Turning off...\n");
  digitalWrite(switchPin, HIGH); // original used HIGH for off
  sendToBroker("report/powerState", "OFF", MQTT_CLIENT_SWITCH);
  addHistoryEvent("Switch OFF (MQTT/Command)");
}

void turnOn() {
  Serial.printf("Turning on...\n");
  digitalWrite(switchPin, LOW); // 
  sendToBroker("report/powerState", "ON", MQTT_CLIENT_SWITCH);
  addHistoryEvent("Switch ON (MQTT/Command)");
}

// -------------------- BELL HANDLING  --------------------
void checkBell() {
  int buttonState = digitalRead(bellPin);
  if (buttonState == LOW && !bellTriggered) {
    return;
  } else if (buttonState == LOW && bellTriggered) {
    bellTriggered = false;
  } else if (buttonState == HIGH && !bellTriggered) {
    bellTriggered = true;
    sendBellReport();
    addHistoryEvent("Doorbell pressed");
  } else if (buttonState == HIGH && bellTriggered) {
    return;
  }
}

void sendBellReport() {  //Avoids sending repeated reports. only once every 5 seconds.
  if (millis() - bellReportSend > 5000) {
    sendToBroker("report/detectionState", "true", MQTT_CLIENT_DOORBELL);
    bellReportSend = millis();
    SPrintln("Doorbell report sent");
  }
}

// -------------------- HISTORY LOG --------------------
void addHistoryEvent(String event) {
  eventHistory[historyIndex] = String(millis() / 1000) + "s: " + event;
  historyIndex = (historyIndex + 1) % HISTORY_SIZE;
  SPrintln("History: " + event);
}

// -------------------- HEARTBEAT LED (from sample) --------------------
void handleHeartbeat() {
  if (!config.wifiLedEnabled) {
    digitalWrite(wifiLed, LOW);
    return;
  }
  static unsigned long lastBlink = 0;
  unsigned long now = millis();
  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastBlink > 250) { digitalWrite(wifiLed, !digitalRead(wifiLed)); lastBlink = now; }
  } else if (!client.connected()) {
    if (now - lastBlink > 1500) { digitalWrite(wifiLed, HIGH); lastBlink = now; }
    else if (digitalRead(wifiLed) == HIGH && now - lastBlink > 100) { digitalWrite(wifiLed, LOW); }
  } else {
    digitalWrite(wifiLed, HIGH);
  }
}

// -------------------- UNUSED BUTTON HANDLERS (placeholder) --------------------
void handleButton() {
  // Placeholder if you have a physical control button;
}
