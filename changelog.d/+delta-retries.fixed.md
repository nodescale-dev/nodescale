A core update sent as a delta is tried again as a delta when the slot was only busy or did not read back what arrived. Before, one such failure sent the whole image instead.
