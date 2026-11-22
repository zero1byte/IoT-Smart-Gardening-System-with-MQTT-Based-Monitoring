# IoT Smart Gardening System with MQTT-Based Monitoring

Repo: https://github.com/zero1byte/IoT-Smart-Gardening-System-with-MQTT-Based-Monitoring

This is a small ESP32 project that looks after a plant for you. It reads soil moisture, temperature, humidity, the water level in a tank, and whether something is close by. Based on those readings it moves a servo that stands in for a water valve, lights an RGB LED to show what's going on, and sends everything over MQTT so I can watch it live on my phone.

I built it for my *IoT Security and Forensics* assignment. It's a working prototype for learning, not something to trust with a real garden.

---

## Demo Video

[Watch the demo video and project files on Google Drive](https://drive.google.com/drive/folders/1ik2fEdSUgr_fwf8gPlTKABiVJw1xyYJs?usp=sharing)

---

## What it does

- Reads soil moisture (average of 10 samples, converted to 0-100 %)
- Reads temperature and humidity with a DHT11
- Estimates how full the water tank is using an HC-SR04 ultrasonic sensor
- Detects nearby obstacles with an IR sensor
- Opens or closes a servo "valve" depending on soil dryness and tank level
- Shows the current state on an RGB LED
- Prints a status dashboard to the Serial Monitor (115200 baud)
- Publishes all readings to an MQTT broker every 2.5 seconds

---

## Hardware used

| Component | What it's for |
|---|---|
| ESP32-WROOM-DA dev board | Brain of the project, and the Wi-Fi |
| Analog resistive soil-moisture module | Soil moisture |
| DHT11 | Temperature and humidity |
| HC-SR04 | Water level in the tank |
| IR obstacle sensor module | Obstacle detection |
| MG90S micro servo | Acts as the water valve |
| KY-009 RGB LED module | Status light |
| Breadboard, jumper wires, USB cable or power bank | Wiring and power |
| Two resistors (voltage divider) | Brings the HC-SR04 ECHO signal from 5 V down to 3.3 V |

---

## Schematic and wiring

![System connection schematic](images/schematic.png)

Please double-check the pin labels, power rails and LED polarity against your own modules before powering anything on.

| Module | Pin | ESP32 GPIO |
|---|---|---|
| Soil sensor | AO | 34 |
| DHT11 | DATA | 4 |
| HC-SR04 | TRIG | 5 |
| HC-SR04 | ECHO (through the voltage divider) | 18 |
| IR sensor | OUT | 19 |
| MG90S servo | Signal (orange wire) | 13 |
| KY-009 RGB | R / G / B | 25 / 26 / 27 |

The HC-SR04 VCC and the servo's red wire go to 5 V, and the servo's brown wire goes to GND. Every module has to share a common ground with the ESP32.

**Two things I ran into or want to flag:**

- **Power:** I powered the servo and the ultrasonic sensor from the ESP32's 5V/VIN pin. A servo can pull enough current to make the board brown out or reset. If that happens to you, use a separate regulated 5 V supply and connect its ground to the ESP32's ground.
- **RGB LED:** the code assumes the KY-009 is common-cathode. Check which pin is the common one on your module, and add current-limiting resistors if it needs them.

---

## How it works

```
Sensors -> ESP32 (threshold logic) -> Servo valve + RGB LED
                |
                +-- Wi-Fi -> Mosquitto broker (laptop) -> Phone MQTT dashboard
```

### Valve logic

| Situation | What the servo does |
|---|---|
| Tank reading is invalid, or water level is below 15 % | Closes (0 degrees) |
| Soil moisture is 35 % or lower (and the tank has water) | Opens (90 degrees) |
| Soil moisture is 45 % or higher | Closes |
| Soil moisture is between 35 % and 45 % | Stays as it was |

That last row is deliberate. The gap between 35 % and 45 % stops the servo from flicking back and forth when the soil is right around the threshold.

### LED colours

| Colour | Meaning |
|---|---|
| Blue | Low water (below 15 %) or the tank sensor isn't giving a valid reading |
| Red | Valve is open because the soil is dry |
| Yellow | Temperature is above 35 C |
| Green | Everything is normal |

### The maths

- Soil moisture %: raw ADC value mapped from `SOIL_DRY = 3000` to `SOIL_WET = 1300` onto 0-100, then clamped
- Distance in cm: `pulse_time_us x 0.0343 / 2`
- Water level %: `(TANK_DEPTH - distance) / TANK_DEPTH x 100`, with `TANK_DEPTH = 20 cm`

---

## MQTT topics

The ESP32 connects to a Mosquitto broker on port 1883 and publishes retained messages every 2.5 seconds.

| Topic | What you get |
|---|---|
| `smartgarden/soil` | Soil moisture in % |
| `smartgarden/temperature` | Temperature in C |
| `smartgarden/humidity` | Relative humidity in % |
| `smartgarden/waterlevel` | Water level in %, or `-1` if the reading is invalid |
| `smartgarden/servo` | `OPEN` or `CLOSED` |
| `smartgarden/ir` | `DETECTED` or `CLEAR` |

Subscribe to `smartgarden/#` to see all of them at once.

---

## What you'll need

- Arduino IDE (I used 1.8.19) with the ESP32 board package installed
- Libraries: DHT sensor library (Adafruit) with Adafruit Unified Sensor, ESP32Servo, and PubSubClient
- [Mosquitto](https://mosquitto.org/) running on a laptop or PC
- An MQTT dashboard app on your phone, such as MQTT Dash or IoT MQTT Panel

---

## Running it yourself

1. Wire everything up as shown in the schematic.
2. Install the libraries and the ESP32 board package in Arduino IDE.
3. Start Mosquitto on your laptop and note its local IP address. For a quick LAN-only demo, this is enough in `mosquitto.conf`:
   ```
   listener 1883
   allow_anonymous true
   ```
   Allow port 1883 through your firewall for the local network only.
4. Open `TA2_IoT.ino` and fill in your details:
   ```cpp
   const char* WIFI_SSID     = "YOUR_WIFI_NAME";
   const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
   const char* MQTT_SERVER   = "192.168.1.xx";   // your broker's IP
   ```
5. Calibrate the sensors. Read the raw soil value with the probe in dry air or soil and again in water, then update `SOIL_DRY` and `SOIL_WET`. Measure from the ultrasonic sensor down to the bottom of your tank and set `TANK_DEPTH`.
6. Select your ESP32 board, upload the sketch, and open the Serial Monitor at 115200 baud.
7. On your phone, connect to the broker's IP on port 1883 and subscribe to `smartgarden/#`.

### What the Serial Monitor looks like

![Serial monitor output](images/serial-monitor.jpeg)

---

## Testing checklist

- [ ] Raw soil values clearly differ between dry and wet, and the calibration is updated
- [ ] DHT11 readings match a reference thermometer or hygrometer
- [ ] Ultrasonic distance matches a ruler
- [ ] IR sensor triggers, and the active-LOW behaviour is confirmed
- [ ] Servo moves between 0 and 90 degrees with no load attached
- [ ] RGB LED shows all four colours
- [ ] Phone receives all six `smartgarden/*` topics

---

## Security and forensics notes

Since this is for an IoT security course, it's worth being upfront about the weak spots. The project uses plain MQTT on port 1883 with anonymous access, which is fine for a demo on a trusted home or lab network and not much else:

- There is no TLS, so anyone on the network path can read or tamper with the messages
- There is no broker authentication, so anyone on the network can connect and publish
- Port 1883 should never be exposed to the internet
- Wi-Fi credentials are hard-coded in the sketch, so don't commit real ones. Keep them in a git-ignored `secrets.h` instead, and change the password if it has ever been shared

On the forensics side, the unencrypted traffic makes this a handy practice target. You can capture it with Wireshark (filter `mqtt` or `tcp.port == 1883`) and see the CONNECT and PUBLISH packets, topic names, payloads, IP addresses and timestamps. The device itself has no tamper-evident logging, trusted timestamps or persistent storage, so it's good for learning and not for producing real evidence.

If you want to harden it: add broker usernames and passwords, switch to TLS on port 8883, restrict the firewall to the local subnet, and give each device its own credentials.

---

## Limitations

- The soil calibration values and tank depth are examples, so you'll need to tune them for your setup
- Resistive soil probes corrode if they're powered all the time
- The DHT11 isn't very accurate, and ultrasonic readings can be thrown off by foam, condensation or an oddly shaped tank
- The servo only simulates a valve. There's no pump, relay or flow sensor, so "OPEN" doesn't prove any water actually moved
- MQTT has no authentication or encryption in this version

---

## Ideas for next steps

- MQTT authentication and TLS
- A real pump or relay with flow feedback
- A capacitive soil sensor and a better temperature sensor such as a DHT22 or BME280
- Persistent, signed event logging
- Non-blocking Wi-Fi reconnect

---

## Repository structure

```
.
├── TA2_IoT.ino
├── README.md
└── images/
    ├── schematic.png
    └── serial-monitor.jpeg
```

## Author

**Your Name**, Your Course / University. GitHub: [zero1byte](https://github.com/zero1byte)

## License

Released under the MIT License. Add a `LICENSE` file, or swap in whichever license you prefer.
