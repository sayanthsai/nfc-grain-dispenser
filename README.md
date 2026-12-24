# NFC Grain Dispenser

Dispenses a chosen weight of rice or wheat after an NFC card and a PIN are checked, with voice prompts.

**Board:** ESP32 Dev Module

## Photos

![NFC Grain Dispenser photo](images/photo.png)

## Circuit diagram

![NFC Grain Dispenser circuit diagram](images/circuit.png)

## How it works

- The user taps a card, enters a PIN on the keypad, then picks the grain and weight.
- Motors run for a set time per kilogram, so the weight is estimated and not measured.
- A DFPlayer speaks each step, an OLED shows it, and a web page lists users and activity.

## Wiring

| Part | Part pin | GPIO |
|---|---|---|
| OLED 128x64 | SDA | 18 |
| OLED 128x64 | SCL | 19 |
| PN532 NFC reader | SDA | 21 |
| PN532 NFC reader | SCL | 22 |
| Rice motor driver | IN | 4 |
| Wheat motor driver | IN | 23 |
| DFPlayer Mini | TX | 16 |
| DFPlayer Mini | RX | 17 |
| 4x4 keypad | Rows 1-4 | 13, 12, 14, 27 |
| 4x4 keypad | Columns 1-4 | 26, 25, 33, 32 |

Also connect power and ground for every part.

## Libraries

Use the esp32 board package by Espressif, version 3.x.

Install these from the Arduino Library Manager:

- ESP Async WebServer (ESP32Async)
- Async TCP (ESP32Async)
- U8g2
- Keypad
- Adafruit PN532
- DFRobotDFPlayerMini

## Setup

1. Open [`nfc-grain-dispenser.ino`](nfc-grain-dispenser.ino) in the Arduino IDE and choose the board.
2. Replace these values in the code with your own:
   - `CHANGE_ME_1234` (the password for the network this device makes, at least 8 characters)
   - `correctPass`, the keypad PIN (set to `0000`)
3. Upload the sketch and open the Serial Monitor to check that it starts.

## Notes

- Change the PIN in the code before using it.
