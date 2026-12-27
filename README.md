# wireless-neopixel (ESP-IDF + Matter)

Matter-kompatible NeoPixel-Steuerung (WS2812B / SK6812 RGB & RGBW) in C/C++ auf Basis von **ESP-IDF v5.5** und **ESP-Matter** — target-agnostisch für **ESP32-C3**, **ESP32-S3** und **ESP32-C6**.

## Features

- **Matter (`Extended Color Light`)** — On/Off, Helligkeit, Farbe (Hue/Sat & XY), Farbtemperatur, On-Network-Commissioning ohne BLE (spart ~100 KB RAM & ~350 KB Flash)
- **Matter QR-Code & Manual Code direkt in der Weboberfläche** (`/config`, SVG on-the-fly generiert via `espressif/qrcode`)
- **SoftAP + Captive Portal** (`NeoPixel-Setup-XXXX`) für die Ersteinrichtung des WLANs
- **Runtime-NeoPixel-Konfiguration** (ohne Reflashen, in NVS gespeichert): GPIO-Pin, LED-Anzahl (1–300), Farbformat (GRB/RGB/GRBW/RGBW), Max-Helligkeit, Boot-Defaults
- **Offline-Web-Frontend (`/`)** mit Live-WebSocket-Sync, Touch-Farbkreis, Weißtemperatur, Effekten (`Solid`, `Rainbow`, `Rainbow Wave`, `Breath`)
- **Timer mit optionalem Deep-Sleep** (für Batteriebetrieb, inkl. konfigurierbarem RTC-Wakeup-Pin)
- **Manuelles GitHub-Release-OTA & lokales Web-OTA** (`/config`): Prüft manuell das neueste GitHub-Release (`latest.json`) passend zum Chip-Target und flasht erst auf Knopfdruck (sicher für Batteriebetrieb); alternativ lokaler `.bin`-Upload (Dual-OTA auf 4 MB Flash mit Rollback-Schutz)
- **Benutzerfreundliche Oberfläche**: Zeitzonen-Dropdown (inkl. optionalem POSIX-Modus), Passwort-Anzeigen-Button im WLAN-Setup & in `/config`, sowie automatische Übernahme der Deep-Sleep-Standardoption auf der Steuerungsseite
- **Target-agnostisch**: GPIO-Listen, Default-Pin, BOOT-Taste und Deep-Sleep-Wakeup-Pins passen sich automatisch an das gewählte Target (`esp32c3`, `esp32s3`, `esp32c6`) an

## Bauen & Flashen

```bash
# ESP-IDF v5.5.4 aktivieren
source ~/.espressif/v5.5.4/esp-idf/export.sh

# Target wählen: esp32c3, esp32s3 oder esp32c6
rm -f sdkconfig
idf.py set-target esp32c3
idf.py build

# Flashen (bei Erstinstallation ggf. einmalig erase-flash)
idf.py -p /dev/ttyACM0 flash monitor
```

## CI-Builds

GitHub Actions (`.github/workflows/build.yml`) baut automatisch Firmware-Images für `esp32c3`, `esp32s3` und `esp32c6` und stellt jeweils:
- `wifi_neopixel-<target>-ota.bin` (für Web-OTA über `/config`)
- `wifi_neopixel-<target>-merged.bin` (komplettes Flash-Image ab Offset `0x0`)

als Build-Artefakte bereit.
