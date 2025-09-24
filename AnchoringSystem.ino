/*
  Anchor Counter - Arduino Opta Pro
  ---------------------------------
  Features:
   - Count anchor chain pulses (A0)
   - Direction input on A1 (HIGH = retrieving)
   - Relay1 = Down, Relay2 = Up
   - Auto-deploy 30m, Auto-retract to 1m
   - Reset counter button (hold 5s)
   - Live HTML dashboard with WebSocket updates

  Hardware:
   - Arduino Opta Pro
   - A0: pulse sensor input
   - A1: 9–30V digital input (retrieving signal)
   - Relay1: Down control
   - Relay2: Up control
   - Ethernet connected to onboard router/MFD

  Author: Fighter
  Date: 2025
*/
// include SPI bus, Ethernet library
#include <SPI.h>
#include <Ethernet.h>

// ------------------- USER CONFIG -------------------
byte fixedMac[] = { 0xA8, 0x61, 0x0A, 0x50, 0x9B, 0x2D };
IPAddress fixedIp(192,168,1,78);
IPAddress gateway(192,168,1,1);
IPAddress subnet(255,255,255,0);
IPAddress dns(192,168,1,1);

// ----------------- Pin Definitions -----------------
// Defines which Arduino pins control your relays and read sensor pulses.
#define RELAY_DOWN_PIN D0   // RELAY_DOWN_PIN → drives the relay to deploy anchor chain, Relay 1 is “down”
#define RELAY_UP_PIN   D1   // RELAY_UP_PIN → drives the relay to retract anchor chain, Relay 2 is “up”
#define PULSE_PIN      A0  // PULSE_PIN → counts pulses from a sensor (maybe hall effect / encoder)
#define DIR_PIN        A1  // indicates direction (chain going out vs coming in). 9–30V detection

// ----------------- Chain counting / calibration -----------------
volatile long chainCount = 0;       // pulse counter
float metersPerPulse = 0.10f;         // metres per pulse - set to match chain link length

// Debounce: ignore pulses closer than this (microseconds)
const unsigned long PULSE_DEBOUNCE_US = 2000UL; // 2 ms - tune if needed
volatile unsigned long lastPulseMicros = 0;

// ----------------- Network -----------------
EthernetServer server(80);          // Ethernet web server listening on port 80 (standard HTTP)
byte mac[6];             // generated MAC
IPAddress ipAssigned;    // assigned (DHCP) IP
bool usingStatic = false;

// Defines 3 system states: manual control, auto deploy, auto retract
enum Mode { MANUAL = 0, AUTO_DEPLOY = 1, AUTO_RETRACT = 2 };

// currentMode starts as MANUAL
volatile Mode currentMode = MANUAL;

// track relay outputs
volatile bool relayDownActive = false;
volatile bool relayUpActive   = false;

// Auto targets (metres)
const float AUTO_DEPLOY_TARGET = 30.0f;
const float AUTO_RETRACT_TARGET = 1.0f;

// Safety: track last time dir input was HIGH/LOW
unsigned long lastDirChangeMs = 0;

// SSE client state (we serve single SSE client)
EthernetClient sseClient;
unsigned long lastSseSend = 0;
const unsigned long SSE_INTERVAL_MS = 1000; // SSE update interval

// Timing for auto actions
unsigned long lastLoopMs = 0;

// ----------------- Function prototypes -----------------
void setupEthernet(); // set up ethernet
void handlePulse(); // hand pulse
void applyRelayState();
void stopRelays();
void handleCommand(String cmd);
void sendJSONState(EthernetClient &client);
void serveDashboard(EthernetClient &client);
void sendSSE(); // broadcast state via SSE to connected client
String macToString(const byte m[6]);

// ------------------- ETHERNET -------------------
void setupEthernet() {
  Serial.println("Starting Ethernet with static IP...");
  if (Ethernet.begin(fixedMac, fixedIp, dns, gateway, subnet)) {
    delay(1000);
    ipAssigned = Ethernet.localIP();
    if (ipAssigned == fixedIp) {
      Serial.println("Static IP OK.");
      usingStatic = true;
      memcpy(mac, fixedMac, 6);
      return;
    }
  }

  Serial.println("Static failed – trying DHCP...");
  byte dhcpMac[6];
  unsigned long seed = analogRead(A2) + millis();
  randomSeed(seed);
  dhcpMac[0] = 0x02; // locally administered MAC
  for (int i = 1; i < 6; i++) {
    dhcpMac[i] = random(0, 256);
  }

  if (Ethernet.begin(dhcpMac) == 0) {
    Serial.println("DHCP also failed – check network!");
  } else {
    ipAssigned = Ethernet.localIP();
    memcpy(mac, dhcpMac, 6);
    usingStatic = false;
    Serial.print("DHCP IP: ");
    Serial.println(ipAssigned);
  }
}

// ----------------- Interrupt handler -----------------
void handlePulse() {
  unsigned long now = micros();
  if ((now - lastPulseMicros) < PULSE_DEBOUNCE_US) return; // debounce
  lastPulseMicros = now;

  // read direction pin and update count accordingly
  int dir = digitalRead(DIR_PIN);
  if (dir == HIGH) {
    // retrieving = subtract
    if (chainCount > 0) chainCount--;
  } else {
    // deploying = add
    chainCount++;
  }
}

String macToString(const byte m[6]) {
  char buf[18];  // "AA:BB:CC:DD:EE:FF" + null terminator
  sprintf(buf, "%02X:%02X:%02X:%02X:%02X:%02X",
          m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(buf);
}

// ----------------- Setup -----------------
void setup() {
  Serial.begin(115200);
  while (!Serial && millis() < 3000) { ; } // give Serial a moment
  
  // Set Pins
  pinMode(RELAY_DOWN_PIN, OUTPUT);
  pinMode(RELAY_UP_PIN, OUTPUT);
  pinMode(PULSE_PIN, INPUT_PULLUP);
  pinMode(DIR_PIN, INPUT);

  // Relay off initially
  stopRelays();
  
  // Attach interrupt for pulse input
  attachInterrupt(digitalPinToInterrupt(PULSE_PIN), handlePulse, RISING);
  
  // Setup Ethernet
  setupEthernet();
  server.begin();
  Serial.print("MAC: ");
  Serial.println(macToString(mac));
  Serial.print("IP: ");
  Serial.println(ipAssigned);

  lastLoopMs = millis();
}

// ----------------- Main Loop -----------------
void loop() {
  EthernetClient client = server.available();
  if (client) {
    // Waits for an incoming HTTP client.
    // Reads the first request line (like GET / HTTP/1.1).
    String req = client.readStringUntil('\r');
    client.readStringUntil('\n'); // consume newline

    if (req.indexOf("GET / ") >= 0) {
      // serve dashboard page
      serveDashboard(client);
    } else if (req.indexOf("GET /state") >= 0) {
      // return JSON with depth + mode
      sendJSONState(client);
    } else if (req.indexOf("GET /cmd?") >= 0) {
      // parse command (e.g. /cmd?UP), run it, return JSON.
      int start = req.indexOf("?") + 1;
      int end = req.indexOf(" ", start);
      String cmd = req.substring(start, end);
      handleCommand(cmd);
      serveDashboard(client);
    } else {
      // return 404 Not Found
      client.println("HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\n\r\nNot Found");
    }

    // delay and close connection
    delay(1);
    client.stop();
  }

  // Handle auto-deploy / retract
  float meters = chainCount * metersPerPulse;
  if (currentMode == AUTO_DEPLOY && meters >= 30.0) {
    // In AUTO_DEPLOY: stop at 30m, Returns to MANUAL mode
    stopRelays();
    currentMode = MANUAL;
  }
  if (currentMode == AUTO_RETRACT && meters <= 1.0) {
    // In AUTO_RETRACT: stop at 1m, Returns to MANUAL mode
    stopRelays();
    currentMode = MANUAL;
  }
}

// ----------------- Command Handling -----------------
// Sets relay pins based on commands
void handleCommand(String cmd) {
  if (cmd == "UP") {
    digitalWrite(RELAY_UP_PIN, HIGH);
    digitalWrite(RELAY_DOWN_PIN, LOW);
    currentMode = MANUAL;
  } else if (cmd == "DOWN") {
    digitalWrite(RELAY_DOWN_PIN, HIGH);
    digitalWrite(RELAY_UP_PIN, LOW);
    currentMode = MANUAL;
  } else if (cmd == "STOP") {
    stopRelays();
    currentMode = MANUAL;
  } else if (cmd == "AUTO30") {
    // deploy until 30m
    digitalWrite(RELAY_DOWN_PIN, HIGH);
    digitalWrite(RELAY_UP_PIN, LOW);
    currentMode = AUTO_DEPLOY;
  } else if (cmd == "AUTO1") {
    // retract until 1m
    digitalWrite(RELAY_UP_PIN, HIGH);
    digitalWrite(RELAY_DOWN_PIN, LOW);
    currentMode = AUTO_RETRACT;
  } else if (cmd == "RESET") {
    chainCount = 0;
  }
}

// ----------------- Apply relay pins from flags -----------------
void applyRelayState() {
  // Relays are active HIGH (adjust if your relays are active LOW)
  digitalWrite(RELAY_DOWN_PIN, relayDownActive ? HIGH : LOW);
  digitalWrite(RELAY_UP_PIN, relayUpActive ? HIGH : LOW);
}

// turns off both relays
void stopRelays() {
  digitalWrite(RELAY_UP_PIN, LOW);
  digitalWrite(RELAY_DOWN_PIN, LOW);

  relayDownActive = false;
  relayUpActive = false;
  currentMode = MANUAL;
  applyRelayState();
}

// ----------------- Returns current state as JSON -----------------
// ex: {"depth": 12.3, "mode": 0}     mode 0=MANUAL, 1=AUTO_DEPLOY, 2=AUTO_RETRACT
void sendJSONState(EthernetClient &client) {
  float meters = chainCount * metersPerPulse;
  client.println("HTTP/1.1 200 OK");
  client.println("Content-Type: application/json");
  client.println("Connection: close");
  client.println();
  client.print("{\"depth\":");
  client.print(meters,1);
  client.print(",\"mode\":");
  client.print(currentMode);
  client.println("}");
}

// ----------------- Returns HTML page with buttons + JavaScript -----------------
void serveDashboard(EthernetClient &client) {
  client.println("HTTP/1.1 200 OK");
  client.println("Content-Type: text/html");
  client.println("Connection: close");
  client.println();
  client.println(R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>Marine Navigation - Advanced Chain Counter</title>
    <link href="https://cdnjs.cloudflare.com/ajax/libs/font-awesome/6.4.0/css/all.min.css" rel="stylesheet">
    <link href="https://fonts.googleapis.com/css2?family=Inter:wght@300;400;500;600;700&display=swap" rel="stylesheet">
    <style>
        :root {
            --primary-gradient: linear-gradient(135deg, #667eea 0%, #764ba2 100%);
            --secondary-gradient: linear-gradient(135deg, #f093fb 0%, #f5576c 100%);
            --dark-gradient: linear-gradient(135deg, #1e3c72 0%, #2a5298 100%);
            --glass-bg: rgba(255, 255, 255, 0.1);
            --glass-border: rgba(255, 255, 255, 0.2);
            --glass-shadow: 0 8px 32px rgba(31, 38, 135, 0.37);
            --text-primary: #ffffff;
            --text-secondary: rgba(255, 255, 255, 0.8);
            --text-muted: rgba(255, 255, 255, 0.6);
            --accent-blue: #00d4ff;
            --accent-purple: #8b5cf6;
            --accent-green: #10b981;
            --warning: #f59e0b;
            --danger: #ef4444;
        }

        * {
            margin: 0;
            padding: 0;
            box-sizing: border-box;
        }

        body {
            font-family: 'Inter', -apple-system, BlinkMacSystemFont, 'Segoe UI', sans-serif;
            background: var(--dark-gradient);
            min-height: 100vh;
            display: flex;
            flex-direction: column;
            position: relative;
            overflow-x: hidden;
        }

        /* Animated background */
        body::before {
            content: '';
            position: absolute;
            top: 0;
            left: 0;
            right: 0;
            bottom: 0;
            background: 
                radial-gradient(circle at 20% 80%, rgba(120, 119, 198, 0.3) 0%, transparent 50%),
                radial-gradient(circle at 80% 20%, rgba(255, 119, 198, 0.3) 0%, transparent 50%),
                radial-gradient(circle at 40% 40%, rgba(120, 219, 255, 0.2) 0%, transparent 50%);
            animation: backgroundShift 20s ease-in-out infinite;
            pointer-events: none;
        }

        @keyframes backgroundShift {
            0%, 100% { transform: translateX(0px) translateY(0px); }
            50% { transform: translateX(20px) translateY(-20px); }
        }

        /* Grid overlay */
        body::after {
            content: '';
            position: absolute;
            top: 0;
            left: 0;
            right: 0;
            bottom: 0;
            background-image: 
                linear-gradient(rgba(255,255,255,0.02) 1px, transparent 1px),
                linear-gradient(90deg, rgba(255,255,255,0.02) 1px, transparent 1px);
            background-size: 30px 30px;
            pointer-events: none;
            animation: gridMove 30s linear infinite;
        }

        @keyframes gridMove {
            0% { transform: translate(0, 0); }
            100% { transform: translate(30px, 30px); }
        }

        .main-container {
            flex: 1;
            display: flex;
            align-items: center;
            justify-content: center;
            padding: 40px 20px;
            z-index: 1;
        }

        .chain-panel {
            background: var(--glass-bg);
            backdrop-filter: blur(20px);
            border-radius: 28px;
            padding: 60px;
            border: 1px solid var(--glass-border);
            box-shadow: var(--glass-shadow);
            min-width: 800px;
            position: relative;
            animation: fadeInUp 0.8s cubic-bezier(0.25, 0.46, 0.45, 0.94);
        }

        @keyframes fadeInUp {
            from {
                opacity: 0;
                transform: translateY(40px);
            }
            to {
                opacity: 1;
                transform: translateY(0);
            }
        }

        /* Floating particles */
        .chain-panel::before {
            content: '';
            position: absolute;
            top: -50%;
            left: -50%;
            width: 200%;
            height: 200%;
            background: radial-gradient(circle, rgba(255,255,255,0.05) 1px, transparent 1px);
            background-size: 50px 50px;
            animation: floatParticles 60s linear infinite;
            pointer-events: none;
        }

        @keyframes floatParticles {
            0% { transform: rotate(0deg) translate(0, 0); }
            100% { transform: rotate(360deg) translate(0, 0); }
        }

        .chain-header {
            display: flex;
            align-items: center;
            gap: 20px;
            margin-bottom: 50px;
            position: relative;
            z-index: 2;
        }

        .anchor-icon {
            width: 70px;
            height: 70px;
            background: linear-gradient(135deg, var(--accent-blue) 0%, var(--accent-purple) 100%);
            border-radius: 20px;
            display: flex;
            align-items: center;
            justify-content: center;
            font-size: 32px;
            color: white;
            box-shadow: 0 10px 30px rgba(0, 212, 255, 0.3);
            position: relative;
            animation: pulse 2s ease-in-out infinite;
        }

        @keyframes pulse {
            0%, 100% { transform: scale(1); }
            50% { transform: scale(1.05); }
        }

        .anchor-icon::before {
            content: '';
            position: absolute;
            top: -2px;
            left: -2px;
            right: -2px;
            bottom: -2px;
            background: linear-gradient(135deg, var(--accent-blue), var(--accent-purple));
            border-radius: 22px;
            z-index: -1;
            opacity: 0.7;
            animation: glow 2s ease-in-out infinite alternate;
        }

        @keyframes glow {
            from { opacity: 0.7; }
            to { opacity: 1; }
        }

        .chain-title {
            color: var(--text-primary);
            font-size: 32px;
            font-weight: 700;
            letter-spacing: -0.02em;
            text-shadow: 0 2px 10px rgba(0, 0, 0, 0.3);
        }

        .status-indicator {
            margin-left: auto;
            display: flex;
            align-items: center;
            gap: 8px;
            padding: 8px 16px;
            background: rgba(16, 185, 129, 0.2);
            border: 1px solid rgba(16, 185, 129, 0.3);
            border-radius: 20px;
            color: var(--accent-green);
            font-size: 14px;
            font-weight: 600;
        }

        .status-dot {
            width: 8px;
            height: 8px;
            background: var(--accent-green);
            border-radius: 50%;
            animation: statusBlink 2s ease-in-out infinite;
        }

        @keyframes statusBlink {
            0%, 100% { opacity: 1; }
            50% { opacity: 0.5; }
        }

        .main-content {
            display: grid;
            grid-template-columns: 1fr 1fr 1fr;
            gap: 40px;
            margin-bottom: 50px;
            position: relative;
            z-index: 2;
        }

        .gauge-section {
            display: flex;
            flex-direction: column;
            align-items: center;
            gap: 20px;
        }

        .modern-gauge {
            width: 180px;
            height: 180px;
            position: relative;
            display: flex;
            flex-direction: column;
            align-items: center;
            justify-content: center;
            background: var(--glass-bg);
            border: 2px solid var(--glass-border);
            border-radius: 50%;
            backdrop-filter: blur(10px);
            box-shadow: 
                0 0 60px rgba(0, 212, 255, 0.2),
                inset 0 0 20px rgba(255, 255, 255, 0.1);
            transition: all 0.4s cubic-bezier(0.25, 0.46, 0.45, 0.94);
        }

        .modern-gauge:hover {
            transform: translateY(-5px) scale(1.02);
            box-shadow: 
                0 20px 80px rgba(0, 212, 255, 0.3),
                inset 0 0 30px rgba(255, 255, 255, 0.15);
        }

        .gauge-bg {
            position: absolute;
            width: 140px;
            height: 140px;
            border: 8px solid rgba(255, 255, 255, 0.1);
            border-radius: 50%;
            border-top-color: var(--accent-blue);
            border-right-color: var(--accent-purple);
            animation: gaugeRotate 4s linear infinite;
        }

        @keyframes gaugeRotate {
            from { transform: rotate(0deg); }
            to { transform: rotate(360deg); }
        }

        .gauge-label {
            color: var(--text-secondary);
            font-size: 14px;
            font-weight: 600;
            text-transform: uppercase;
            letter-spacing: 0.1em;
            margin-bottom: 8px;
            z-index: 1;
        }

        .gauge-value {
            color: var(--text-primary);
            font-size: 36px;
            font-weight: 700;
            z-index: 1;
            text-shadow: 0 2px 10px rgba(0, 0, 0, 0.3);
        }

        .gauge-unit {
            color: var(--text-muted);
            font-size: 16px;
            font-weight: 500;
            z-index: 1;
        }

        .special-indicator {
            position: absolute;
            bottom: 15px;
            right: 15px;
            color: var(--accent-blue);
            font-size: 20px;
            animation: sparkle 2s ease-in-out infinite;
        }

        @keyframes sparkle {
            0%, 100% { opacity: 0.5; transform: scale(1); }
            50% { opacity: 1; transform: scale(1.2); }
        }

        .depth-section {
            display: flex;
            flex-direction: column;
            align-items: center;
            justify-content: center;
            background: var(--glass-bg);
            border: 1px solid var(--glass-border);
            border-radius: 24px;
            padding: 30px;
            backdrop-filter: blur(15px);
            box-shadow: var(--glass-shadow);
            transition: all 0.3s ease;
        }

        .depth-section:hover {
            transform: translateY(-3px);
            box-shadow: 0 15px 50px rgba(31, 38, 135, 0.5);
        }

        .depth-label {
            color: var(--text-secondary);
            font-size: 16px;
            font-weight: 600;
            text-transform: uppercase;
            letter-spacing: 0.1em;
            margin-bottom: 10px;
        }

        .depth-value {
            color: var(--text-primary);
            font-size: 48px;
            font-weight: 700;
            text-shadow: 0 4px 20px rgba(0, 0, 0, 0.3);
            background: linear-gradient(135deg, var(--accent-blue), var(--accent-purple));
            -webkit-background-clip: text;
            -webkit-text-fill-color: transparent;
            background-clip: text;
        }

        .chain-controls {
            display: flex;
            flex-direction: column;
            align-items: center;
            gap: 15px;
        }

        .control-btn {
            width: 60px;
            height: 60px;
            background: linear-gradient(135deg, var(--accent-blue) 0%, var(--accent-purple) 100%);
            border: none;
            border-radius: 16px;
            color: white;
            cursor: pointer;
            display: flex;
            align-items: center;
            justify-content: center;
            font-size: 24px;
            transition: all 0.3s cubic-bezier(0.25, 0.46, 0.45, 0.94);
            box-shadow: 0 10px 30px rgba(0, 212, 255, 0.3);
            position: relative;
            overflow: hidden;
        }

        .control-btn::before {
            content: '';
            position: absolute;
            top: 0;
            left: -100%;
            width: 100%;
            height: 100%;
            background: linear-gradient(90deg, transparent, rgba(255,255,255,0.2), transparent);
            transition: left 0.5s;
        }

        .control-btn:hover::before {
            left: 100%;
        }

        .control-btn:hover {
            transform: translateY(-5px) scale(1.05);
            box-shadow: 0 20px 50px rgba(0, 212, 255, 0.5);
        }

        .control-btn:active {
            transform: translateY(-2px) scale(0.98);
        }

        .navigation-bar {
            background: var(--glass-bg);
            backdrop-filter: blur(20px);
            padding: 20px 0;
            border-top: 1px solid var(--glass-border);
            box-shadow: 0 -10px 40px rgba(31, 38, 135, 0.2);
            position: relative;
            z-index: 2;
        }

        .nav-container {
            display: flex;
            justify-content: center;
            gap: 20px;
            max-width: 1000px;
            margin: 0 auto;
        }

        .nav-item {
            display: flex;
            flex-direction: column;
            align-items: center;
            gap: 8px;
            cursor: pointer;
            transition: all 0.3s cubic-bezier(0.25, 0.46, 0.45, 0.94);
            padding: 16px 20px;
            border-radius: 16px;
            position: relative;
            overflow: hidden;
        }

        .nav-item::before {
            content: '';
            position: absolute;
            top: 0;
            left: 0;
            right: 0;
            bottom: 0;
            background: linear-gradient(135deg, var(--accent-blue), var(--accent-purple));
            opacity: 0;
            transition: opacity 0.3s ease;
            border-radius: 16px;
        }

        .nav-item.active::before {
            opacity: 0.2;
        }

        .nav-item:hover::before {
            opacity: 0.1;
        }

        .nav-item:hover {
            transform: translateY(-5px);
        }

        .nav-icon {
            width: 50px;
            height: 50px;
            background: var(--glass-bg);
            border: 1px solid var(--glass-border);
            border-radius: 14px;
            display: flex;
            align-items: center;
            justify-content: center;
            font-size: 20px;
            color: var(--text-primary);
            backdrop-filter: blur(10px);
            box-shadow: var(--glass-shadow);
            transition: all 0.3s ease;
            position: relative;
            z-index: 1;
        }

        .nav-item:hover .nav-icon {
            background: linear-gradient(135deg, var(--accent-blue), var(--accent-purple));
            transform: scale(1.1);
        }

        .nav-label {
            color: var(--text-secondary);
            font-size: 14px;
            font-weight: 600;
            position: relative;
            z-index: 1;
            transition: color 0.3s ease;
        }

        .nav-item.active .nav-label,
        .nav-item:hover .nav-label {
            color: var(--text-primary);
        }

        .floating-stats {
            position: absolute;
            top: 30px;
            right: 30px;
            display: flex;
            gap: 15px;
            z-index: 3;
        }

        .stat-card {
            background: var(--glass-bg);
            backdrop-filter: blur(15px);
            border: 1px solid var(--glass-border);
            border-radius: 16px;
            padding: 15px 20px;
            color: var(--text-primary);
            font-size: 14px;
            font-weight: 600;
            box-shadow: var(--glass-shadow);
            animation: floatUp 6s ease-in-out infinite;
        }

        .stat-card:nth-child(2) {
            animation-delay: 2s;
        }

        .stat-card:nth-child(3) {
            animation-delay: 4s;
        }

        @keyframes floatUp {
            0%, 100% { transform: translateY(0px); }
            50% { transform: translateY(-10px); }
        }

        /* Responsive design */
        @media (max-width: 1024px) {
            .chain-panel {
                padding: 40px;
                min-width: auto;
                width: 95%;
            }
            
            .main-content {
                grid-template-columns: 1fr;
                gap: 30px;
            }
            
            .floating-stats {
                position: static;
                justify-content: center;
                margin-bottom: 30px;
            }
        }

        @media (max-width: 768px) {
            .nav-container {
                gap: 10px;
                flex-wrap: wrap;
            }
            
            .nav-item {
                padding: 12px 16px;
            }
            
            .chain-title {
                font-size: 24px;
            }
            
            .gauge-value {
                font-size: 28px;
            }
        }
    </style>
</head>
<body>
    <div class="floating-stats">
        <div class="stat-card">
            <i class="fas fa-wifi"></i> Signal: Strong
        </div>
        <div class="stat-card">
            <i class="fas fa-satellite"></i> GPS: Active
        </div>
        <div class="stat-card">
            <i class="fas fa-battery-three-quarters"></i> 87%
        </div>
    </div>

    <div class="main-container">
        <div class="chain-panel">
            <div class="chain-header">
                <div class="anchor-icon">
                    <i class="fas fa-anchor"></i>
                </div>
                <div class="chain-title">Advanced Chain Counter</div>
                <div class="status-indicator">
                    <div class="status-dot"></div>
                    System Active
                </div>
            </div>
            
            <div class="main-content">
                <div class="gauge-section">
                    <div class="modern-gauge">
                        <div class="gauge-bg"></div>
                        <div class="gauge-label">Heading</div>
                        <div class="gauge-value" id="headingValue">0</div>
                        <div class="gauge-unit">°</div>
                        <div class="special-indicator">
                            <i class="fas fa-snowflake"></i>
                        </div>
                    </div>
                </div>
                
                <div class="depth-section">
                    <div style="margin-top: 15px; margin-bottom: 15px; color: var(--text-muted); font-size: 12px;">
                        <button class="control-btn" onclick="sendCmd('RESET')" title="UP">
                            <i class="fas fa-reset gauge-label">RESET</i>
                        </button>
                    </div>
                    <div class="depth-label">Current Depth</div>
                    <div class="depth-value" id="depthValue">5.2</div>
                    <div class="gauge-unit">meters</div>
                    <div style="margin-top: 15px; color: var(--text-muted); font-size: 12px;">
                        <button class="control-btn" onclick="sendCmd('STOP')" title="UP">
                            <i class="fas fa-reset gauge-label">STOP</i>
                        </button>
                    </div>
                </div>
                
                <div class="chain-controls">
                    <button class="control-btn" onclick="sendCmd('UP')" title="UP">
                        <i class="fas fa-chevron-up"></i>
                    </button>
                    <div class="modern-gauge">
                        <div class="gauge-bg"></div>
                        <div class="gauge-label">Chain Length</div>
                        <div class="gauge-value" id="chainLength">0</div>
                        <div class="gauge-unit">m</div>
                    </div>
                    <button class="control-btn" onclick="sendCmd('DOWN')" title="DOWN">
                        <i class="fas fa-chevron-down"></i>
                    </button>
                </div>
            </div>
        </div>
    </div>
    
    <nav class="navigation-bar">
        <div class="nav-container">
            <div class="nav-item" data-section="bilges">
                <div class="nav-icon">
                    <i class="fas fa-tint"></i>
                </div>
                <div class="nav-label">Bilges</div>
            </div>
            <div class="nav-item" data-section="power">
                <div class="nav-icon">
                    <i class="fas fa-bolt"></i>
                </div>
                <div class="nav-label">Power</div>
            </div>
            <div class="nav-item" data-section="navigation">
                <div class="nav-icon">
                    <i class="fas fa-compass"></i>
                </div>
                <div class="nav-label">Navigation</div>
            </div>
            <div class="nav-item" data-section="levels">
                <div class="nav-icon">
                    <i class="fas fa-chart-bar"></i>
                </div>
                <div class="nav-label">Levels</div>
            </div>
            <div class="nav-item" data-section="alarms">
                <div class="nav-icon">
                    <i class="fas fa-exclamation-triangle"></i>
                </div>
                <div class="nav-label">Alarms</div>
            </div>
            <div class="nav-item active" data-section="chain">
                <div class="nav-icon">
                    <i class="fas fa-anchor"></i>
                </div>
                <div class="nav-label">Chain</div>
            </div>
            <div class="nav-item" data-section="settings">
                <div class="nav-icon">
                    <i class="fas fa-cog"></i>
                </div>
                <div class="nav-label">Settings</div>
            </div>
        </div>
    </nav>

    <script>
        let chainLength = 0;
        let heading = 0;
        let depth = 0.0;
         
        async function fetchState() {
            const response = await fetch(`http://192.168.1.78/state`);
            const data = await res.json();
            document.getElementById('depthValue').textContent = data.depth.toFixed(1);
        }

        async function sendCmd(cmd) {
            await fetch(`http://192.168.1.78/cmd?${cmd}`);
            fetchState();
        }

        // Navigation interaction
        document.querySelectorAll('.nav-item').forEach(item => {
            item.addEventListener('click', function() {
                document.querySelectorAll('.nav-item').forEach(nav => nav.classList.remove('active'));
                this.classList.add('active');
                
                // Add ripple effect
                const ripple = document.createElement('div');
                ripple.style.cssText = `
                    position: absolute;
                    border-radius: 50%;
                    background: rgba(255,255,255,0.3);
                    width: 60px;
                    height: 60px;
                    animation: ripple 0.6s linear;
                    left: 50%;
                    top: 50%;
                    transform: translate(-50%, -50%);
                    pointer-events: none;
                `;
                this.appendChild(ripple);
                setTimeout(() => ripple.remove(), 600);
            });
        });
        
        // Add ripple animation
        const style = document.createElement('style');
        style.textContent = `
            @keyframes ripple {
                to {
                    transform: translate(-50%, -50%) scale(2);
                    opacity: 0;
                }
            }
        `;
        document.head.appendChild(style);
        
        // Simulate real-time data updates
        setInterval(() => {
            // Subtle heading changes
            heading += (Math.random() - 0.5) * 2;
            if (heading < 0) heading += 360;
            if (heading >= 360) heading -= 360;
            document.getElementById('headingValue').textContent = Math.round(heading);
            
            // Subtle depth changes
            depth += (Math.random() - 0.5) * 0.1;
            if (depth < 1) depth = 1;
            if (depth > 50) depth = 50;
            document.getElementById('depthValue').textContent = depth.toFixed(1);
            fetchState();
        }, 3000);
        
        // Add keyboard shortcuts
        document.addEventListener('keydown', (e) => {
            if (e.key === 'ArrowUp') {
                e.preventDefault();
                sendCmd('UP');
            } else if (e.key === 'ArrowDown') {
                e.preventDefault();
                sendCmd('DOWN');
            }
        });
        
        // Add smooth scrolling and parallax effects
        let mouseX = 0;
        let mouseY = 0;
        
        document.addEventListener('mousemove', (e) => {
            mouseX = (e.clientX / window.innerWidth) * 2 - 1;
            mouseY = (e.clientY / window.innerHeight) * 2 - 1;
            
            document.querySelector('.chain-panel').style.transform = 
                `translateX(${mouseX * 5}px) translateY(${mouseY * 5}px)`;
        });
    </script>
</body>
</html>
)rawliteral");
}