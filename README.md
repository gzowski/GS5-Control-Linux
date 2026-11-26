# GS5-Control-Linux
Creative Sound Blaster GS5 controller for Linux

Reverse engineered outputs from the Windows desktop application.

To compile run: gcc -O2 -Wall -o gs5-control gs5-control.c $(pkg-config --cflags --libs gtk+-3.0)

## Features
* Change effect lighting colours
* Lighting speed settings
* Preset colour effects (Rainbow)
* Toggle lighting on/off
* Toggle Superwide mode on/off
* Switch lighting mode
* Adjust lighting brigthness
