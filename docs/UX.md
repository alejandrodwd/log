# UX

**log** is a disposable camera. It has one button, one LED, two glanceable gauges and an optical viewfinder.

## Controls and feedback

| Part | What it does |
| --- | --- |
| **Shutter button** | The only input. Wakes the camera, takes the picture and goes back to sleep. No half-press. |
| **Optical viewfinder** | A plain see-through finder with no screen. Tuned for the ~30 mm-equivalent field of view. |
| **Status LED** | Short pulses for events (see below). Off the rest of the time. |
| **Battery bar** | A very-low-power gauge. Shows charge at a glance and holds its state with no power. |
| **Storage bar** | The same kind of gauge, showing how full the SD card is. |

## Lives in deep sleep

The camera is asleep unless it is taking a photo. There is no on/off state from the user's point of view.

On shutter press:
1. MCU wakes (~2 ms)
2. Auto exposure (fixed lens, so only exposure time and gain)
3. Capture a RAW frame
4. Write RAW to SD
5. Green blink means it saved
6. Update the battery and storage bars only if they changed
7. Back to deep sleep

## Status LED

| Pattern | Meaning |
| --- | --- |
| Single green blink | Photo written to SD |
| Red rapid flashes | Long exposure in progress |
| Slow blinking yellow | Charging |
| Static green | Charged (while plugged in) |
| Rapid blinking red | Battery dying, shutting down |
| Quick green flashes | USB data transfer |

## Battery dying

- Detect voltage below the threshold
- Finish any SD write in progress and close the file
- Rapid red blink, then everything off

## USB-C

- One port for both charging and transfer
- Charge-only by default. The desktop "develop" tool switches the camera into transfer mode, so plugging into any computer doesn't start transfer on its own.
- While plugged in, USB powers the system and charges the battery with whatever is left over.
