# CartPunch wiring guide

This matches your current breadboard. **The only new wiring is the battery
divider (4 × 2.2 kΩ).** The Nextion and GM65 stay exactly where they are.

## 1. Pin map

| Part | Wire | ESP32 pin | Notes |
|---|---|---|---|
| Nextion 7" | 5V | + rail | |
| | GND | − rail | |
| | RX | **D17** | ESP32 *sends* on 17 (TX2) |
| | TX | **D16** | ESP32 *listens* on 16 (RX2) |
| GM65 scanner | 5V | + rail | |
| | GND | − rail | |
| | RX | **D32** | ESP32 *sends* on 32 |
| | TX | **D33** | ESP32 *listens* on 33 |
| Battery sense | divider middle | **D34** | new, see section 3 |
| ESP32 | VIN | + rail (5 V) | |
| | GND | − rail | |
| MicroSD module | CS | **D5** | backup card, see section 5 |
| | SCK | **D18** | |
| | MOSI | **D23** | |
| | MISO ("MOSO") | **D19** | |
| | VCC | + rail (5 V) | the module has its own 3.3 V regulator |
| | GND | − rail | |

> **Serial wires cross over.** The device's TX goes to the ESP32's RX.
> That's why the firmware *listens* on 16 (where the Nextion TX wire is) and
> *talks* on 17. You don't need to move any wire. If the screen or scanner
> doesn't respond, just swap the two pin numbers in `include/config.h`
> (`PIN_NEXTION_RX/TX` or `PIN_SCANNER_RX/TX`).

## 2. Power

```
 2S 18650 pack (7.4 V, 8.4 V full)
        │
  ┌─────┴──────────┐   USB-C in (for charging)
  │ 2S charger     │◄──────────
  │ BAT+  BAT−     │
  └──┬────────┬────┘
     │        │
   [ON/OFF SWITCH]  (on the + wire)
     │        │
     ├──────────────────► battery divider (section 3)
     │        │
  ┌──┴────────┴──┐
  │ LM2596  IN+ IN−
  │        OUT+ OUT−  ← SET TO 5.0 V FIRST (multimeter!)
  └──┬────────┬──┘
     │        │
   + rail   − rail ──► ESP32 VIN/GND, Nextion 5V/GND, GM65 5V/GND
```

1. **Before** connecting anything to the LM2596 output, power it from the
   battery and turn the small brass screw until the multimeter reads **5.0 V**
   between OUT+ and OUT−. Brand-new LM2596 boards often output 8 V or more,
   which would destroy the ESP32 and the Nextion.
2. Put the ON/OFF switch on the battery **+** wire, between the charger and the
   LM2596 input.
3. All grounds (battery −, LM2596 −, ESP32 GND, Nextion GND, GM65 GND) must be
   connected together on the − rail.
4. The 7" Nextion can draw 500 mA or more. The LM2596 can supply up to 2 A,
   which is fine.
5. Leave the battery switch **ON** while uploading code over USB.

## 3. Battery voltage divider (new)

You have 2.2 kΩ resistors. Use **four**:

```
Battery + (AFTER the switch)
     │
   [2.2k]
     │
   [2.2k]        three in series = 6.6 kΩ  (top)
     │
   [2.2k]
     │
     ├───────────► ESP32 D34
     │
   [2.2k]        one = 2.2 kΩ  (bottom)
     │
    GND (− rail)
```

* Pin voltage = battery ÷ 4. At 8.4 V (full) that's 2.1 V, which is safe for the ESP32.
* D34 is an "ADC1" pin, so it keeps working while Wi-Fi is on.
* It uses about 1 mA. Connecting it **after** the switch means it draws nothing
  while the cart is off.
* Optional: a 100 nF capacitor from D34 to GND makes readings steadier.

If you use different resistors later, change `BATTERY_DIVIDER_TOP_OHMS` /
`BATTERY_DIVIDER_BOTTOM_OHMS` in `include/config.h`.

## 4. Signal voltage check (5 minutes, recommended)

The ESP32 pins are **3.3 V only**. Most GM65 modules and Nextion displays send
3.3 V signals even when powered from 5 V. To check:

1. Power everything on.
2. Measure with a multimeter between the **GM65 TX wire** and GND (DC volts).
3. **About 3.3 V** means fine. **About 5 V** means add a divider on that wire:
   `GM65 TX ── 2.2k ──┬── D33`, then `D33 ── 2.2k ── 2.2k ── GND`.
4. Repeat for the **Nextion TX wire** (D17).

## 5. MicroSD backup card

The slot on the Nextion only loads `.tft` files into the screen. The separate
MicroSD **module** is the cart's backup (picture: `docs/sd-card-wiring.png`).
The cart works the same without it.

Card: FAT32 (a 16 GB microSDHC is fine). The cart writes:

| File | What |
|---|---|
| `/CARTPUNCH/sessions.csv` | one line per finished session (opens in Excel) |
| `/CARTPUNCH/sessions/<id>.json` | the full record of each session |
| `/CARTPUNCH/log.txt` | copy of the event / sync log |
| `/CARTPUNCH/products.db` | copy of the product list, updated after every sync |

If the product list in flash is missing or damaged at startup, it is restored
from the card (no internet needed). Serial Monitor command `sd` shows the status.
