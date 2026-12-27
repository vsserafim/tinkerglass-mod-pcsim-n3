# PC Sim N3

**Fly a PC simulator in the DJI Goggles N3, over the USB cable.** It is a mod for [tinkerglass](https://github.com/tinkerglass-org/tinkerglass)
that turns the goggles into the PC's screen.

**It only works on the Goggles N3.** On the Goggles 3, use [PC Display](https://github.com/tinkerglass-org/tinkerglass-mod-pcdisplay), from the
tinkerglass project.

It is an early version that does one thing: it receives the video, shows it and leaves when you press Back. There is no sound and no head tracking.

## Before you use it

- **Use it on the ground, with the drone off.** While it is open it covers the whole screen, so you would not see the drone's picture. Nothing opens it
  except you.
- **While it is open, anyone on the goggles' network can send it a picture**, through TCP port 9153, without a password. Over the cable, that is only
  your PC.
- Mods run on goggles that have no recovery mode. Use it at your own risk.

## What you need

- Goggles N3 with firmware `01.00.0900` and a tinkerglass version that supports them.
- A USB-C cable that carries data.
- A PC with Windows 10 or 11 and [Goggles Utils](https://github.com/vsserafim/goggles-utils), which needs an NVIDIA graphics card.

## How to install it

1. Turn the goggles on, connect them over USB, open the [tinkerglass web app](https://tinkerglass.org/app/) and click **Connect**.
2. Until a tinkerglass maintainer reviews this mod, it counts as untrusted. Open **More** in the Overview, turn on **Developer mode** and tick **Show and
   install untrusted mods**.
3. In **Mods** > **Add or remove mods**, add this repository's address, or the `tinkerglass-mod-zv300.zip` of the
   [latest release](https://github.com/vsserafim/tinkerglass-mod-pcsim-n3/releases/latest), and install.

## How to use it

1. Connect the goggles to the PC and wait for them to finish starting.
2. On the goggles, in the `tinkerglass` row of the menu, open `Mods` > `PC Sim N3` > `Open`. A black screen says `Waiting for the PC`.
3. On the PC, open **VTX** in Goggles Utils, choose the target below and the screen or window of the simulator, and click **Transmit**. The first time,
   it asks to set up the goggles' USB network.
4. **Press Back on the goggles to leave.** DJI's screen comes back.

| Goggles Utils | Target | Frames per second |
|---|---|---|
| 0.4.0 or newer | `Goggles N3: Tinkerglass (PC Sim)` | 120, already chosen |
| 0.3.0 or older | `Visor (PC Sim)` | Change it to 120 |

**Why 120, if DJI rates the screen of the Goggles N3 at 60 Hz?** Because each picture the screen takes is newer. In the simulation below, that is about
12 ms less delay. 120 also divides evenly into 60, which 100 does not. It only helps if the simulator gives that many: look at the new pictures per second
in VTX, and let the simulator run faster than 120, without vertical sync.

Stopping the transmission does not close the mod. It goes back to the waiting screen, and you can transmit again.

## When it does not work

The reason stays on the mod's page, in `Mods` > `PC Sim N3`, until the next time you open it:

| On the page | What it means |
|---|---|
| `Waiting for the PC` | The goggles did their part. If the PC does not connect, look at the USB network |
| `Waiting for the video plane` | The drone's picture still holds the screen. It waits up to 25 s, with a black screen |
| `Did not start`, `the decoder gave no picture in 3 s` | The video decoder opened and did not decode |
| `Did not start`, `port 9153: ...` | Another program is using the port |
| `Did not start`, with another text | The button, DJI's screen or the video library failed. The text says which |

The full log is in the goggles' console, in `Logs` > `PC Sim N3`. Every 10 seconds it notes how many frames were received, decoded and shown, and the
decode time. Please add it when you [open an issue](https://github.com/vsserafim/tinkerglass-mod-pcsim-n3/issues).

## What was tested

- **On a real Goggles N3**, firmware `01.00.0900`, by the author, on December 26, 2026: version 0.1.0 showed the PC's screen sent by Goggles Utils,
  and version 0.1.2, with VTX at 120 frames per second and 50 Mb/s, was better to fly a simulator with than 60 and 100 had been. That is how it looked
  to the author, not a measurement.
- **On the same goggles, later that night, with Goggles Utils 0.4.0** and its `Goggles N3: Tinkerglass (PC Sim)` target: a simulator at 120 frames per
  second, 6 minutes at 30 Mb/s and 4 at 50 Mb/s in the PC's log. The author also had a session longer than 10 minutes, which was not timed. The screen
  stayed on, and the drone's picture came back after the mod was closed, without restarting the goggles.
- **What the goggles reported in those sessions:** at 60, 100 and 120 frames per second, the display took the pictures at the rate they came and reported
  no drops. It does not mean that all of them were seen: a display that replaces a picture may give it back like one that was shown.
- **In a simulation, not on goggles:** the program against a fake 60 Hz display that shows only the newest picture, with 4 ms to decode. From the capture
  on the PC to the display took 29 ms on average at 60 frames per second and 17 ms at 120. That the display of the Goggles N3 shows only the newest was
  measured by OpenN3Display. If it does not, the mod notices, holds fewer pictures and says so in the log.
- **On the PC:** 26 automated tests against a fake version of DJI's video library, also with memory and thread sanitizers. The real VTX of Goggles Utils
  sent 1,440 frames in 12 seconds, at 120 per second, and all of them arrived intact.
- **Not measured on the goggles:** the delay and the real rate of the screen.
- **Only one pair of goggles was tested.** Check on the ground that the drone's picture comes back on yours before you fly. How long the screen stays on in
  a very long session is not known.

## How it works

- **It is a program of its own.** Nothing of this mod runs inside DJI's interface, and nothing runs at all while it is closed. If it crashes, DJI's screen
  comes back by itself, because the system releases the lock that kept it hidden.
- **The protocol** is the one of PC Sim, from the Visor mod: the PC connects to TCP port 9153, says the size and the rate, and sends H.264 at 1920 x 1080.
- **The video is never copied.** The hardware decoder writes each picture into a buffer, and the display shows that same buffer.
- **Only the newest frame matters.** If the PC sends more than the goggles show, the display takes the newest at each refresh and the others are skipped, so
  the delay does not grow. The log says the real rate of the panel.
- **After a loss, the picture holds until the next full frame** instead of showing a smeared one.
- **The waiting screen is an H.264 frame** that takes the same path. If you can read it, the decoder and the display work.

| File | What it is |
|---|---|
| `pc_sim.c` | The program: network, Back button, DJI's screen and log |
| `video.c`, `video.h` | The decoder and the video plane |
| `waiting_h264.h`, `waiting.sh` | The waiting screen and the script that makes it |
| `test/` | The tests. `goggles.c` plays DJI's video library |

## Building and testing

You need Linux, or WSL, with Node 24, pnpm and the Android NDK. The tests also need a C compiler.

```sh
git clone https://github.com/tinkerglass-org/tinkerglass
git clone https://github.com/vsserafim/tinkerglass-mod-pcsim-n3 tinkerglass/mods-external/serafim_pc_sim
cd tinkerglass && git checkout 63d0d18 && pnpm install
pnpm exec node --import tsx --import ./host/leftovers.ts --test --test-concurrency=1 mods-external/serafim_pc_sim/test/*.test.ts
pnpm tg dev pack --dir=mods-external/serafim_pc_sim
```

## Credits and license

[AGPL-3.0-or-later](LICENSE). It derives from two projects, and the notices are in [`NOTICE`](NOTICE):

| From | What came from it | License |
|---|---|---|
| [PC Display](https://github.com/tinkerglass-org/tinkerglass-mod-pcdisplay) 0.7.0, commit `51423e0` | The decoder, the video plane, the lock on DJI's screen and the idea of the waiting screen | AGPL-3.0-or-later |
| [OpenN3Display](https://github.com/nitinbngowda/OpenN3Display), commit `a5dc3e0` | What it proved on the N3: the order things are opened in, the newest frame rule, the `debug_hub` functions and the takeover by a new connection | GPL-3.0-or-later |

This project is not affiliated with DJI, tinkerglass or Visor.
