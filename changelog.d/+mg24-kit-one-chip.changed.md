The MG24 dev kit's image (`dk_mg24_app`) runs Thread on its one chip directly, with no coprocessor
link inside it: `nodescale_core` takes `ONECHIP` for a board with no coprocessor. The kit is a Thread
router with 64 message buffers and 10 children, and no longer carries BLE or OpenThread's CLI (`ot`);
`nb` still lists its neighbors. The new `radio` command shows its Thread transmit power, set with
`dm node txPwrCoproc`, and shows and sets its antenna.
