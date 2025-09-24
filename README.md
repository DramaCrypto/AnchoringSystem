# 🚢 AnchoringSystem

## 1. **Define Requirements & Gather Inputs**

* ✅ Confirm **pulse rate**: How many pulses does A0 generate per chain link? (e.g. 1 pulse = 1 link, or encoder ratio).
* ✅ Confirm **chain link length** (e.g. 0.3 m per link). This lets us convert pulses → metres.
* ✅ Decide **network setup**: Will the Opta Pro use a fixed IP or DHCP?
* ✅ Decide if the MFD will access via **Ethernet cable** (recommended) or WiFi (Opta Pro doesn’t have WiFi onboard).
* ✅ Confirm whether you want **persistent storage** (EEPROM/Flash) so the counter survives power loss.

---

## 2. **Hardware Wiring**

* **Inputs**

  * **A0 (pulse)**: Connect to chain counter sensor (e.g. hall effect or reed switch). Must be 0–5 V logic level.
  * **A1 (direction input)**: Connect to 9–30 V sense. Use a voltage divider or Opta Pro’s analog input scaling to safely detect this.

* **Relays**

  * Relay 1 = “DOWN” (deploy). Wire to windlass down control.
  * Relay 2 = “UP” (retrieve). Wire to windlass up control.

* **Ethernet**

  * RJ45 port from Opta Pro → boat’s network → MFD browser.

---

## 3. **Arduino Sketch (Firmware)**

* **Libraries**

  * `Ethernet.h` (network stack)
  * `ArduinoWebsockets.h` (real-time updates)
  * `ArduinoJson.h` (serialize data for dashboard)

* **Core Logic**

  1. Interrupt on **A0 pulses** → increment or decrement counter depending on A1 state.
  2. Convert pulse count → **metres deployed**.
  3. Relay control logic:

     * Manual up/down.
     * Auto-deploy 30 m → stop at target.
     * Auto-retract to 1 m → stop at target.
     * Abort routine instantly if opposite relay pressed or power lost.
  4. State tracking: relay state, auto routine active, metres deployed.

* **Safety**

  * Prevent both relays ON simultaneously.
  * Auto-stop if no pulses detected (sensor failure).

---

## 4. **Web Dashboard**

* **HTML/CSS/JS (served from Opta Pro)**

  * Show:

    * Current chain out (metres)
    * Relay state (up/down/idle)
    * Auto-routine status
  * Buttons: Up, Down, Auto-30 m, Auto-1 m
  * Reset (hold 5 sec)

* **Live Updates**

  * Use AJAX → send JSON messages (`{ "meters": 12.3, "relay": "down", "mode": "manual" }`)
  * JS updates DOM without page reload.

---

## 5. **Testing**

* **Dry Bench Test**

  * Use a signal generator or button on A0 to simulate pulses.
  * Toggle A1 high/low to test increment vs decrement.
  * Verify relays click.

* **Network Test**

  * Load `http://opta.local` or IP on a laptop.
  * Confirm dashboard shows updates in real time.

* **Deck Test**

  * Connect to actual windlass.
  * Deploy/retrieve with real chain.
  * Compare measured chain out vs displayed metres. Adjust calibration factor.

---

## 6. **Final Integration**

* Save calibration factor in EEPROM (so it survives reset).
* Add watchdog/reset to handle network dropouts.
* Seal Opta Pro enclosure against marine environment (salt + moisture).

---

# 🛠 Deliverables

1. **Arduino sketch (.ino)** with comments.
2. **Embedded HTML/CSS/JS** page in PROGMEM or SPIFFS.
3. **Setup notes + wiring diagram** (A0, A1, Relay1, Relay2, RJ45).

