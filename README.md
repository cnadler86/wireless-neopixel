# wireless-neopixel

Kabellose Steuerung eines NeoPixel- (WS2812) LED-Streifens/-Rings mit MicroPython
auf einem ESP32 (z.B. ESP32-C3). Steuerung über eine Weboberfläche (WebSocket,
Live-Updates) und optional über MQTT. Inklusive Timer mit Deep-Sleep und einem
Web-File-Manager für Updates ohne USB-Kabel.

## Features

- 🎨 **Farbsteuerung** über Color-Picker im Browser (Live-Sync über WebSocket)
- 🌈 **Regenbogen-Effekt** mit einstellbarer Geschwindigkeit und Verzögerung
- ⏱️ **Timer**: nach X Minuten oder zu einer Uhrzeit ausschalten → Deep-Sleep
- 📡 **MQTT** (optional): Status-Publish und Fernsteuerung
- 📁 **Web-File-Manager**: Dateien hochladen/herunterladen/löschen, Board neustarten — ganz ohne USB
- 💾 **Farbe speichern**: aktueller Farbwert wird in `config.py` persistiert

## Hardware

- ESP32 / ESP32-C3 mit MicroPython
- NeoPixel/WS2812 an einem Daten-Pin (Standard: GPIO 8, onboard-RGB vieler C3-Boards)

## Setup

1. **MicroPython** auf das Board flashen.
2. **Abhängigkeiten** auf das Board kopieren (via `mip` oder manuell):
   - [`microdot`](https://github.com/miguelgrinberg/microdot) inkl. `microdot/websocket`
   - [`mqtt_as`](https://github.com/peterhinch/micropython-mqtt) (nur falls MQTT genutzt wird)
   - `neopixel`, `ntptime` sind in MicroPython enthalten
3. **`config.py` anpassen** (siehe unten).
4. **Projektdateien** auf das Board kopieren: `main.py`, `config.py`, `front_end.py`,
   `neopixel_as.py`, `timer_as.py`, `file_manager.py`, `index.html`, `file_manager.html`.
5. Board neu starten — `main.py` läuft automatisch.

## Konfiguration (`config.py`)

```python
np_pin = 8            # Daten-Pin des NeoPixel
np_count = 1          # Anzahl der LEDs

wifi_ssid = ''        # WLAN-Name
wifi_password = ''    # WLAN-Passwort

mqtt_server = None    # z.B. '192.168.1.10' — None deaktiviert MQTT
mqtt_port = 1883

red = 100             # zuletzt gespeicherte Farbe (wird von "Save Color" überschrieben)
green = 100
blue = 100

default_timer = 60*15 # Auto-Aus-Timer in Sekunden beim Start (0 = aus)
```

Optional zusätzlich (per `getattr`-Default in `main.py`):
`hostname` (Default `wireless-neopixel`).

## Bedienung

Nach dem Verbinden gibt das Board seine IP im Log aus. Im Browser öffnen:

- **`http://<board-ip>/`** — LED-Steuerung (Farbe, Rainbow, Timer)
- **`http://<board-ip>/files`** — File-Manager

### Updates ohne USB

1. `http://<board-ip>/files` öffnen.
2. Geänderte Dateien hochladen (Button oder Drag & Drop).
3. „Board neustarten" klicken, damit die neuen Dateien aktiv werden.

## MQTT-Topics

Publish (vom Board):

| Topic        | Inhalt                    |
|--------------|---------------------------|
| `led/status` | `online` / `offline`      |
| `led/color`  | `r,g,b` (z.B. `255,0,128`) |
| `led/on`     | `true` / `false`          |

Subscribe (Steuerung des Boards):

| Topic          | Inhalt                    |
|----------------|---------------------------|
| `led/SetOn`    | `true` / `false`          |
| `led/SetColor` | `r,g,b` (jeweils 0–255)   |

## Projektstruktur

| Datei                | Zweck                                                |
|----------------------|------------------------------------------------------|
| `main.py`            | Einstieg: WLAN, Tasks, GC-/Frequenz-Tuning, Shutdown |
| `neopixel_as.py`     | `NPController` (LED-Logik, Rainbow) + `MQTTManager`  |
| `timer_as.py`        | `TimerManager` (Delay-/Uhrzeit-Timer, Callbacks)     |
| `front_end.py`       | `FrontendManager`: Microdot-Webserver + WebSocket    |
| `file_manager.py`    | File-Manager-Routen (list/upload/download/delete/reboot) |
| `index.html`         | Steuerungs-Oberfläche                                 |
| `file_manager.html`  | File-Manager-Oberfläche                               |
| `config.py`          | Konfiguration + gespeicherte Farbe                   |

## Performance-Hinweise

- CPU läuft im Normalbetrieb auf halber Taktfrequenz (Stromsparen) und wird nur
  während des Rainbow-Effekts hochgetaktet.
- Der Garbage Collector ist über `gc.threshold()` konfiguriert statt manuell in
  Schleifen zu laufen.
- Log-Level steht auf `INFO`. Zur Fehlersuche in `main.py` auf `logging.DEBUG` setzen.
