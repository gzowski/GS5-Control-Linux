# GS5-Control-Linux 1.0

Creative Sound Blaster GS5 controller for Linux.

<p align="center">
  <img src="Images/gs5_main.jpg" width="45%" alt="GS5 Control - Main window">
  <img src="Images/gs5_aurora.jpg" width="45%" alt="GS5 Control - Aurora Mode">
  <br>
  <img src="Images/gs5_peak.jpg" width="45%" alt="GS5 Control - Peak (Sound activated) Mode">
  <img src="Images/gs5_rainbow.jpg" width="45%" alt="GS5 Control - Rainbow Move">
</p>

Reverse engineered outputs from the Windows desktop application.

## Features

- Change effect lighting colours
- Lighting speed settings
- Preset colour effects (Rainbow)
- Toggle lighting on/off
- Toggle Superwide mode on/off
- Switch lighting mode
- Adjust lighting brightness

## Building

To compile, run:

```bash
gcc -O2 -Wall -o gs5-control gs5-control.c $(pkg-config --cflags --libs gtk+-3.0)
```

## Authors

James Gzowski & AI
