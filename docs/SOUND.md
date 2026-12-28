# Sound

Experimental. Cards behind an Intel HD Audio controller play and record: that is the
sound of most laptops and boards. With `CONFIG_SND=y`, the default, programs find what
they know from Linux:

- `/dev/snd` and `/proc/asound`, for alsa-lib, PipeWire and PulseAudio. A desktop finds
  the card by itself and mixes all programs that play.
- `/dev/dsp` and `/dev/mixer` (OSS) over the same card, for programs that use those.

A program that opens `/dev/dsp` itself has the card alone. While it plays, or while the
sound server does, the other one gets "Device or resource busy".

Windows programs ([WINDOWS.md](WINDOWS.md)) play through the sound server where one
runs, together with everything else. Without one they use `/dev/dsp`, and say so on
their error output when another program has it.

`CONFIG_SND=n` leaves an older, smaller driver: `/dev/dsp` and `/dev/mixer`, playback only.

## Where it was tried

- KDE Plasma with PipeWire in a virtual machine: `pw-play`, `aplay`, Firefox and a
  Windows program, alone and two at a time.
- An HP Victus 16 laptop, through its speakers: `/dev/snd` with PipeWire, together with a
  Windows game, and `/dev/dsp` with the older driver.

In a virtual machine, sound that asks for a short delay, as games do, can crackle.
PipeWire knows a virtual machine by `/sys/class/dmi`, which Ranix does not have yet, and
so does not take the longer buffer it takes there under Linux. This helps:

    pw-metadata -n settings 0 clock.min-quantum 1024
