The MG24 dev kit's image (`dk_mg24_app`) runs Python applications in the MicroPython VM, as a WP2
does, with `machine` on the kit's Qwiic connector, its IMU's SPI bus and its two buttons
(`board.py`). It replaces the kit's built-in simulated envsensor. The kit's flash now holds
LittleFS, an application slot and NVM3 at its top, so a kit that ran an earlier `dk_mg24_app`
starts once with its stored settings cleared.
