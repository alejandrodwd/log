# log

**A digital disposable camera that never runs out.**

One button, a fixed lens, no screen. Point, press, and forget about it. Storage and battery are sized so you practically never fill it or charge it. Photos stay as undeveloped RAW sensor data on the card until you plug the camera into a computer and *develop* them, the way film works.

<p align="center">
  <img src="photos/IMG_0025.jpg" width="720" alt="A living room with a lit Christmas tree, shot on the prototype">
  <br><sub>Shot on the prototype: OV5647 at its full 2592×1944, saved as RAW10 to the SD card, developed on a laptop with <code>tools/debayer.py</code></sub>
</p>

---

## The idea

Normal cameras run a heavy image pipeline on the device (demosaic, noise reduction, white balance, colour science, JPEG) before you ever see a picture. **log** skips all of that. It wakes up, logs the raw sensor data to the SD card, and goes straight back to sleep. That's where the name comes from: it's less a camera than a sensor-data logger.

The image processing happens later on a much more powerful laptop or phone. So:

- Each shot costs very little power, so the battery lasts a very long time.
- There's no screen and no review. You find out what you got when you develop it, like a disposable.
- The "look" comes from the develop software, so it can be changed after the fact.

## Final hardware (target)

| | |
| --- | --- |
| **MCU** | ESP32-P4 ([DFRobot FireBeetle 2 ESP32-P4](https://wiki.dfrobot.com/SKU_DFR1172_FireBeetle_2_Board_ESP32_P4)) |
| **Sensor** | Sony IMX477 (12.3 MP, 1/2.3"), MIPI CSI-2 |
| **Lens** | Fixed, ~30 mm-equivalent (around a 5–6 mm M12/CS lens on the IMX477). No focus, no aperture changes. |
| **Storage** | microSD, RAW only |
| **Controls** | One shutter button |
| **Feedback** | Status LED, plus two very-low-power gauges for battery and storage |
| **Viewfinder** | Simple optical, no screen |
| **Power** | Li-ion, USB-C charging. Lives in deep sleep between shots. |
| **Body** | 3D printed (coming soon) |

Photos only. No video, and nothing extra. See [docs/UX.md](docs/UX.md) for how the camera behaves.

## Current state

🟡 **Prototype on the bench.** The pieces work separately and haven't been put together yet.

- [x] ESP32-P4 captures a RAW frame over MIPI CSI (the ISP is bypassed, so data passes through unprocessed)
- [x] Prototype sensor: **OV5647** (Pi Camera v1) at its full **2592×1944** RAW10 (our own sensor mode; ESP-IDF's ISP driver stops at 1920 wide, worked around since the ISP is bypassed)
- [x] RAW frames written to the SD card (6.3 MB in ~0.65 s), read back and checksummed
- [x] Card shows up as a USB drive on the second USB-C port (11 MB/s)
- [x] Develop script: dead-pixel repair, Malvar-He-Cutler demosaic, white balance, colour matrix, JPEG out
- [x] Auto exposure (the sensor's own, target lowered to keep highlights)
- [ ] Shutter button, wake from deep sleep, capture, sleep (BOOT button takes a photo for now)
- [ ] Status LED and battery/storage gauges
- [ ] Switch to the IMX477 and the final lens
- [ ] A proper "develop" app
- [ ] 3D-printed body

## Repo layout

```
firmware/   ESP-IDF project for the ESP32-P4 (capture -> SD card, USB drive)
tools/      Laptop-side scripts: copy photos over serial, and develop them
photos/     Sample frames from the prototype
docs/       UX notes (FireBeetle datasheets go in docs/datasheets/, which git ignores)
```

## Build and flash the firmware

Requires [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/latest/esp32p4/get-started/) **v5.5**.

```bash
cd firmware
idf.py set-target esp32p4   # only the first time
idf.py build flash
```

Prototype wiring: OV5647 on the board's MIPI CSI connector, SCCB on SDA = GPIO7 and SCL = GPIO8, and the MIPI PHY powered from LDO channel 3 at 2.5 V (set in `idf.py menuconfig`).

## Get photos off the prototype

Each boot takes a photo, and so does each press of BOOT. Photos are saved as `IMG_nnnn.RAW` (packed MIPI RAW10) on the SD card.

1. **Pull the SD card** and put it in the computer. This is the fastest way.
2. **USB drive:** connect **only** the second USB-C port (U8, the High-Speed one) to the computer. The card mounts as a drive. Both ports feed the same 5 V rail, so if the other port is also connected, whichever cable goes in second never connects.
3. **Serial fallback (slow, ~90 s per photo):** on the console port (U5):
   ```bash
   python tools/pull.py /dev/cu.usbmodemXXXX --ls      # list the card
   python tools/pull.py /dev/cu.usbmodemXXXX           # copy new photos into ./photos
   ```

## Develop

```bash
python3 -m venv tools/.venv && tools/.venv/bin/pip install -r tools/requirements.txt

tools/.venv/bin/python tools/debayer.py "/Volumes/NO NAME" --out ~/Pictures/log   # a whole card
tools/.venv/bin/python tools/debayer.py photos/IMG_0025.RAW                       # one photo -> .jpg
```

Size and bit depth are guessed from the file length. `--compare` writes all four Bayer orders side by side, `--half` is a fast preview, and `--flat` / `--no-color` turn off the contrast and colour steps.

## Links

- [Parts list](https://docs.google.com/spreadsheets/d/1g4Ym4sb6JhJaKEYnE7KL9LD2w2BUYxX-ag6FzVgjLCY/edit?usp=sharing)
- [Early design sketches](https://photos.app.goo.gl/Gv5jLC1rmz65GuRt6)
- [Inspiration](https://photos.app.goo.gl/AoriSC286rdQe35p7)
- [FireBeetle 2 ESP32-P4 wiki](https://wiki.dfrobot.com/SKU_DFR1172_FireBeetle_2_Board_ESP32_P4) (datasheet and schematics)
