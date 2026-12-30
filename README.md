# AudioRoute

This is an Ultrahand/Tesla overlay with a background sysmodule for choosing where the Switch sends its
audio, per console mode. Typical use: docked to a monitor without speakers, but you want sound out
of the built-in speakers (fallback), or to your preferred output target (e.g. headphones),
or you wish to change the audio output while it's already docked (without needing to undock and redock the Switch).

Builds on the idea of [switch_internal_speakers_nro](https://github.com/paulocode/switch_internal_speakers_nro),
which forces `audctlSetDefaultTarget(AudioTarget_Speaker)` once. HOS resets that on every
dock change, so this also has a small sysmodule that re-applies your choice automatically.

## Parts

| Path | What |
|---|---|
| `overlay/` | Overlay (`AudioRoute.ovl`) built on [libultrahand](https://github.com/ppkantorski/libultrahand), vendored in `overlay/lib/libultrahand`. Gives the Ultrahand look and its click/navigation sounds. |
| `sysmodule/` | Background module, program ID `420000000000A0D1`. Polls dock state + config, re-applies the target, optionally logs. |
| `common/` | Config format, log writer and helpers shared by both. |

Config lives at `sdmc:/config/audioroute/config.ini`:

```ini
docked=speaker       # system | speaker | headphone | tv | usb | bluetooth
handheld=system
log=0                # 1 = write the debug log
unmute_at_boot=0     # 1 = sysmodule clears all output mutes when it starts
```

`system` means "don't touch, let HOS decide". With `docked=system`, HOS already uses
HDMI by default and switches to the jack when headphones are plugged in or to the USB DAC if you plug that in to the dock.

## Overlay

![AudioRoute's overlay](Screenshot.jpg "The overlay.")

- **Console mode:** displays whether you're in docked or handheld mode.
- **Output now:** the audio output actually in use by the Switch (right now).
- **Background service:** shows Running / Stopped / Not installed. Press `A` to stop or start
  the sysmodule (`pmshellTerminateProgram` / `pmshellLaunchProgram`). Stopping it leaves the
  current output as it is until the next dock change. It is not mandatory to use.
- **When docked / When handheld:** press `A` to cycle System → Speakers → Headphones → TV / HDMI
  → USB audio → Bluetooth. USB audio is only offered while a USB audio device is in use by
  audio (HOS accepted it), and the rule only forces output 4 (USB) while that's true: unplugged,
  it acts like System and applies again when the device is back. Whenever the output is USB
  audio and the device goes away, or the console is docked/undocked, the service hands the
  output back to HOS at once (audio left on a missing USB device can freeze the console).
  Applied with `SetOutputTarget`, which overrides the headphone jack and holds through
  plugging and unplugging. System releases the override (value 0). While Bluetooth audio
  is connected, the sysmodule leaves the output to HOS ("Output now" shows "Bluetooth (rules
  paused)"), and releases any leftover override once per connection. Nothing is forced in the first 45 s after boot.
  Bluetooth is only offered when a Bluetooth audio device is paired. It never
  forces anything with SetOutputTarget: it releases any override, then asks HOS once to
  connect the paired device (on choosing the rule, on redocking into it, and at startup).
  If the device is off, it reconnects by itself later as usual. A wired rule doesn't
  disconnect a Bluetooth device that is already connected: while one is connected the
  service steps aside.
- **Volume:** 0–100% bar for whichever output is active, mapped onto the console's volume
  steps (0–15).
- **Mute all outputs:** mutes Speaker, Headphone, TV, USB and Bluetooth targets.
- **Unmute all at startup:** HOS saves output mutes across reboots. With this on, the
  sysmodule clears them when it starts. That's the earliest point it runs, and it also
  covers crashes and a dead battery, where an unmute-at-shutdown would never run.
- **Switch output now:** one-shot switch, cycling Speakers → Headphones → TV / HDMI → USB audio → Bluetooth → Auto
  (Auto = `SetOutputTarget 0`, HOS decides). USB and/or Bluetooth only appear if their device is connected and recognized.
  Works with or without the background service. With the service running, a rule other than System
  puts its own choice back, so keep the output rules on System for manual switching.
  If a Bluetooth device is playing, it is disconnected first (see below at "Switching away from connected Bluetooth breaks it
  until reboot"), instead of switching around it.
- **Channels:** the channel mode of the output playing now. The `A` button cycles through the modes it
  takes: TV/HDMI has Auto, Stereo, Mono, 5.1; while the speakers, USB and Bluetooth support Stereo and Mono;
  the wired headphones can't be changed (audio rejects that target; same in 16.1.0, 19.0.1, 23.6.0). It uses audctl
  `SetOutputModeSetting` (cmd 14, stored in system settings like "TV Sound", kept across
  reboots) plus `SetAudioOutputMode` (cmd 10, applies it now), and checks each change by
  reading it back, because audio ignores an unsupported mode without an error. With
  System Settings' "Mono audio" on, everything plays in mono anyway. 5.1 needs HDMI to a
  device that takes multichannel PCM.
- **Bluetooth device:** shows whether a device is connected. The `A` button disconnects it, or
  reconnects the last one (device must be on). Uses btm:sys DisconnectAudioDevice /
  ConnectAudioDevice, the same calls as System Settings.
- **Play test sound:** plays Ultrahand's notification sound through the active output.
  Works even with Ultrahand's sound effects turned off. Needs the sound files in
  `sdmc:/config/ultrahand/sounds/` (they come with Ultrahand).
- **Debug log:** turns `log=1` on or off. The sysmodule picks it up within a second. Not necessary for normal use.
- **File:** the location (path) of the debug log file.
- **Dump USB info:** if you have a USB DAC/device connected, test if it gets recognized with this option (or for troubleshooting).
- **Dump Bluetooth info:** if you have a Bluetooth device paired, test if it gets recognized with this option (or for troubleshooting).

If the sysmodule isn't running, the overlay still applies the rule once when you change it.
It won't survive a redock, though. If you frequently dock and undock, the sysmodule's use is recommended.

## Debug log

`sdmc:/config/audioroute/log.txt`, rotated to `log.old.txt` past 128 KB. Lines are
stamped with seconds since boot. `sys` lines come from the sysmodule, `ovl` lines from the overlay:

```
[   41.250] sys ---- started, HOS 21.0.1
[   41.250] sys config: docked=speaker handheld=system
[   41.250] sys mode: docked
[   41.500] sys targets: default=TV / HDMI active=TV / HDMI
[   41.500] sys     Speakers   vol=8 mute=no connected=n/a
...
[   43.000] sys forcing Speakers (was TV / HDMI) -> rc=0x0
[   43.250] sys targets: default=Speakers active=Speakers  (set by us)
[   95.750] sys targets: default=Speakers active=Headphones  (changed by HOS)
[  120.000] ovl volume Speakers -> 10/15 (67%) rc=0x0
```

The sysmodule logs:

- every change of the default target and the active target, marked "set by us" or
  "changed by HOS";
- a per-output snapshot with each change: volume, mute, and connected state (connected
  only on firmware below 18.0.0);
- dock changes, config changes, and every `SetDefaultTarget` call with its result code.

## Building

Needs devkitPro (`devkitA64` + `libnx`) and the portlibs libultrahand links against:

```sh
(dkp-)pacman -S switch-curl switch-zlib switch-mbedtls
make  # builds both and assembles dist/ + AudioRoute.zip
```

Or push to GitHub: `.github/workflows/build.yml` builds in the `devkitpro/devkita64`
container and uploads `dist/` as an artifact.

## Installation

Copy the contents of the latest `AudioRoute` release (zip file) to the SD card root:

```
switch/.overlays/AudioRoute.ovl
atmosphere/contents/420000000000A0D1/exefs.nsp
atmosphere/contents/420000000000A0D1/flags/boot2.flag
atmosphere/contents/420000000000A0D1/toolbox.json
```

Reboot, or start the sysmodule from the overlay (or ovl-sysmodules).

## Firmware support

| Firmware | Rules | Bluetooth rule / device item |
|---|---|---|
| 20.0.0+ | All outputs, forced with `SetOutputTarget` and read back (tested on 23.6.0; RE only for 20.3.0, 21.2.0, 22.1.0) | Yes (tested on 23.6.0) |
| 13.0.0-19.x | All outputs with `SetOutputTarget`, applied without readback (from RE of audio 13.2.1/16.1.0/18.1.0/19.0.1, untested) | Yes (btm:sys, untested) |
| below 13.0.0 | Fallback, as above | No (no Bluetooth audio in HOS) |

### Still to check on hardware

1. Firmware 13.0.0-19.x: blind forcing (RE only). A debug log there should show
   "forcing output ... (was unknown)" after rule and dock changes, and the sound should move.
2. Firmware 20.0.0-20.2.x: assumed to match 20.3.0 (checked by RE, like 21.2.0 and 22.1.0).
3. Test various firmware versions to confirm they work properly.

## Testing remarks and limitations

Found on hardware (HOS 23.6.0, using the debug log):

- **`SetOutputTarget` (cmd 15) is the real switch.** Its values are libnx's `AudioTarget`:
  1 - speakers, 2 - wired headphones, 3 - TV/HDMI, 4 - USB (see below). 0 hands the choice back to HOS
  (speakers, or USB/Bluetooth when connected). 5 (Bluetooth) only produced a low hiss, so it
  isn't offered. 6 is out of range: `0x6ac`, then a crash of the audio service on a second
  call. The override survives plugging/unplugging headphones; the sysmodule re-applies it
  if anything else (e.g. docking) changes it.
- **USB with nothing attached is dangerous.** Forcing value 4 right after boot froze the
  console (grey screen, no input). The USB rule only works if the system recognizes a USB
  sound output. If you still end up in a frozen state, the recovery: set `handheld=system` / `docked=system` in
  `config.ini` from a PC, by using a [text editor](https://github.com/vgmoose/vgedit) homebrew app,
  or delete the sysmodule's `boot2.flag`.
- **Switching away from connected Bluetooth breaks it until reboot (23.6.0).** Leaving a connected device with
  `SetOutputTarget` breaks Bluetooth audio until reboot, `audio` stops its stream, but its output controller
  (`BtAudioAttachEventTask`) isn't told, so coming back never re-issues the start. Bluetooth's own stream also
  stays flagged as started with a send queue nobody drains: a direct `SendAudioData` test took about 250 ms of data, then
  failed with 2113-3005 (0x177a71, queue full). Even a later HOS disconnect/reconnect only brings back a stream with
  `SinkVolumeNotSupported` (stuck volume, no sound). Disconnecting the device with btm:sys and reconnecting it later
  goes through audio's normal detach/attach, with working sound and volume.
  *Recovery without reboot is possible:* plug wired headphones in (HOS drops Bluetooth audio), unplug, then
  reconnect the device in System Settings. Sound returns, but the device reconnects as
  `SinkVolumeNotSupported` (no AVRCP absolute volume), so its volume stays where it was and the
  console can only lower it until a reboot. You shouldn't encounter or need this workaround anymore,
  as the Bluetooth device simply gets disconnected and reconnected when switching, which keeps its expected behaviour.
- **`SetDefaultTarget` (cmd 7) only sets the fallback** when nothing is plugged in, and
  accepts only Speaker and TV. It's used only below 13.0.0.
- **Speakers can be left muted** by "Mute When Headphones Are Disconnected"; forcing
  Speakers unmutes them once.
- **TV volume and mute returned an error** with an HDMI sink that doesn't take audio.
- **HDMI + anything else at once** isn't possible: one output target only.
- **Dock detection** uses `apmGetPerformanceMode` (Boost = docked), same as libultrahand.

## External DACs

If you want to use one with the Nintendo Switch, you have to make sure to get a device that supports **UAC1, stereo,
a 16-bit format, and a fixed 48 kHz or 44.1 kHz rate**. Hi-res only or UAC2-only devices aren't going to work, and neither will
devices that only advertise a continuous rate range.

Knowing all those limitations, what options are there for the Nintendo Switch?

### 1. Get a HDMI audio extractor

*(Assuming that you already have a DAC)*

If you don't mind losing out on 5.1 PCM and you're fine with stereo audio, this is probably the cheapest path
you can take with your existing setup. You will use an optical cable instead of USB. Most audio extractors can
only extract analog stereo and/or S/PDIF (uncompressed 2.0 and compressed 5.1, while the Switch outputs it uncompressed).

### 2. Get a SMSL PO100 Pro (or something similar to it)

*(Assuming that you already have a DAC)*

A little more expensive than a HDMI audio extractor. This device gets audio via UAC1 and converts it into optical or
coaxial output. This is probably the best option if you don't want to compromise on 5.1, and still wish to keep your existing
DAC/audio setup that is only compatible with UAC 2.0.

### 3. Get a UAC1-capable DAC

*(If you don't have anything yet, or don't mind getting a new 'toy')*

You need to do your own research for this, as there are not as many choices to pick from. This also depends on where you're
located, and whether you want to use this in handheld mode or you're only interested in docked mode or both.
Here are some options:

- Products from JDS Labs, such as the [Atom DAC 2+](https://jdslabs.com/product/atom-dac-2-plus) (if needed, pair it with
a separate headphone amp, or you can get it in one using the [Atom 2 Bundle](https://jdslabs.com/bundle/atom-2-bundle)).
The drawback is that JDS Labs is not the best option if you're in the EU or outside the US, as you'll have to pay customs and
(probably) higher shipping/delivery fees, as well as more time-consuming warranties.
- Some Schiit products from its gaming line, such as the Schiit Gunnr, Schiit Fulla E
- Some FiiO products, such as the **FiiO KA11** or **FiiO K11**
- Some Fosi Audio products, such as the Fosi Audio K7 or Fosi Audio K5 Pro
- Some iFi Audio products, such as the iFi GO Link Max, iFi Zen Dac 3
- Shanling UA7
- Topping DX5 II
- [Neutron HiFi DAC V1](https://store.neutronhifi.com/products/neutron-hifi-dac-v1)
- **Audirect ATOM3**
- Hi-Unit HSE-AD02 (if you're willing to buy it from Japan)

The bold ones are the ones I have and tested (confirmed working) - you need to switch the FiiO ones to UAC 1 first (KA11 needs an Android
app called "FiiO Control", on the K11 you use/press the volume knob for 2 seconds to enter its settings and then rotate left/right until UAC).
The Audirect ATOM3 simply works through the USB-C port of the Switch (in handheld mode). The KA11 and ATOM3 can probably work using a USB-C
to USB-A adapter on the dock as well, which I didn't try (I tested the K11 at the dock, which works there).

This list is by no means extensive with all options or anything - just a couple of options I found on the web.
This can get outdated as time passes, the audio devices can get new editions or codenames, so make sure to check yourself
before committing to a purchase. My recommendation: pick one that's available in your region (I'd avoid intercontinental shipping),
in your budget range, and covers your needs/requirements. However, I'm not liable if it won't work with the Switch as described or
intended, since I mainly checked if they have UAC1 support you can switch to and/or if specs or the manufacturer claims
Nintendo Switch support (although it is possible that some may only work with the Switch 2).

Note that external DACs (at least those intended for desktop use) may get powered on only on the dock. Dongles or smaller ones
on the Switch USB-C's port should be fine - you need to test this yourself to see what works. Still, it's better to carry small
stuff along with the Switch anyway.

If you don't want to restrict your options so severely, it might be better to get a SMSL PO100 Pro or a HDMI audio
extractor and call it a day, especially if you already have an expensive audio setup that you don't want to change (or add another DAC)
just because of the Nintendo Switch or another gaming console itself.
