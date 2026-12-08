# Camera Test Public Snapshot

This folder is a limited public snapshot of the OV5640 single-frame capture application for the MicroPhase Z7-Lite Z7010.

## Included

- `main.c`: the application entry point with UART diagnostics, OV5640 setup sequencing, VDMA frame capture, cache maintenance, and BMP/FatFs write logic.
- `DEBUG_REPORT.md`: board bring-up and debugging notes with the verified capture format and diagnostics.

## Intentionally not included

The local application also depends on MicroPhase sources in `src/ov5640` and `src/emio_sccb_cfg`. Those files carry a redistribution restriction, so they are not copied into this public repository. The Vivado Block Design, XDC/IP repository, XSA, bitstream, BSP, ELF, and captured BMP are also not included here. This folder is therefore a source snapshot, not a self-contained buildable project.

To recreate a complete build, use the matching vendor-authorized sources and the local Vivado/Vitis 2023.2 project, then export the matching hardware platform.
