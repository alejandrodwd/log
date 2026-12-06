# log

**A digital disposable camera that never runs out.**

One button, a fixed lens, no screen. Point, press, and forget about it. Storage and battery are sized so you practically never fill it or charge it. Photos stay as undeveloped RAW sensor data on the card until you plug the camera into a computer and *develop* them, the way film works.

<p align="center">
  <img src="photos/early/raw10_1280x960_GBRG_corrected.jpg" width="640" alt="One of the first frames from the prototype">
  <br><sub>One of the first frames from the prototype (OV5647, 1280×960 binned, developed on a laptop with <code>tools/debayer.py</code>)</sub>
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
- [x] Prototype sensor: **OV5647** (Pi Camera v1), 1280×960 2×2-binned RAW10 @ 45 fps mode
- [x] Frame sent to a laptop over USB serial (base64) and developed in Python
- [x] Working Bayer-order detection, grey-world white balance and gamma in the develop script
- [ ] Write RAW frames to the SD card
- [ ] Shutter button, wake from deep sleep, capture, sleep
- [ ] Auto exposure
- [ ] Status LED and battery/storage gauges
- [ ] Switch to the IMX477 and the final lens
- [ ] USB-C transfer and a proper "develop" app
- [ ] 3D-printed body

## Repo layout

```
firmware/   ESP-IDF project for the ESP32-P4 (capture -> serial for now)
tools/      Laptop-side scripts: receive frames, and debayer/develop them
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

## Get a photo off the prototype

```bash
pip install -r tools/requirements.txt

# 1. Wait for a frame on the serial port, then press RESET on the board
python tools/capture.py /dev/cu.usbmodemXXXX
#    -> frame.raw + frame_BGGR.png

# 2. Develop it properly (writes all four Bayer orders plus a comparison sheet)
python tools/debayer.py frame.raw            # size guessed from file length
python tools/debayer.py frame.raw --full     # full-res bilinear demosaic
```

## Links

- [Parts list](https://docs.google.com/spreadsheets/d/1g4Ym4sb6JhJaKEYnE7KL9LD2w2BUYxX-ag6FzVgjLCY/edit?usp=sharing)
- [Early design sketches](https://photos.app.goo.gl/Gv5jLC1rmz65GuRt6)
- [Inspiration](https://photos.app.goo.gl/AoriSC286rdQe35p7)
- [FireBeetle 2 ESP32-P4 wiki](https://wiki.dfrobot.com/SKU_DFR1172_FireBeetle_2_Board_ESP32_P4) (datasheet and schematics)
