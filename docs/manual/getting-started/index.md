# Getting started

These pages take you from a fresh clone to a kernel drawing on an HDMI display.
They are written so that someone outside the team can rebuild the whole project
alone. There are three stages, and each one ends with a check that tells you it
worked:

| Stage | You need | You get |
| --- | --- | --- |
| [1. Simulate](simulate.md) | A Linux PC | The GPU passes its test suites in Verilator |
| [2. Build](build.md) | Vivado and Vitis 2025.2 | A bitstream and a host program |
| [3. Run on the board](board.md) | A Zynq-7020 board and an HDMI display | A kernel animating the display |

You can stop after any stage. Each stage only needs the ones before it, and the
third can also start from the files of a [release](board.md#without-building),
without Vivado or Vitis.

## What you need

- **A PC with Linux.** Any distribution works: [Install the tools](install.md)
  lists what to install. The team builds on Arch Linux.
- **About 30 GB of disk** for Vivado and Vitis, if you build the hardware.
- **For the board:**
    - the Smart Zynq SL board (Zynq-7000 `xc7z020clg484-1`), which the design is
      made for: its pins are in `hardware/constraints/smart_zynq.xdc`;
    - the cables for the board's JTAG and its USB serial port;
    - an HDMI display and cable.

> **Note:** Another board with a Zynq-7020 needs its own constraints file, and
> may need changes to the block design. See [Run on the board](board.md#another-board).

## Get the code

```bash
git clone https://github.com/RISCV-GPGPU/GPGPU.git
cd GPGPU
```

Every command in these pages runs from this folder, through `./gpgpu`. Its first
run installs the Python packages it needs in `.venv`.

Then [install the tools](install.md).
