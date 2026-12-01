# Build the hardware and the host

This stage makes the three files the board needs: the bitstream of the FPGA, the
initialization script of the Zynq processor, and a program that runs on the
processor from the moment it starts. It needs Vivado and Vitis 2025.2, from
[Install the tools](install.md#for-the-hardware).

## Build

```bash
./gpgpu vivado system:build    # the bitstream and the hardware platform (XSA)
./gpgpu vitis build:all        # the processor's platform, on that hardware
./gpgpu --set 'software.runtime.arguments=["0"]' software programs:ripple:boot
```

The last command builds the `ripple` program for the board's processor, to run
at boot. `ripple` draws moving rings and patterns over the whole display, and
changes every frame, so you can tell at a glance that the GPU is running. Its
argument is the number of frames; `0` runs until you press a key on the serial
port. The arguments are built into the program: to change them, or to run
another program, build it again with `programs:<program>:boot`.

Each command shows its stages as it goes; add `--plain` for a plain log. Each
command reruns only what changed since the last build. The first Vivado build
takes the longest, typically several tens of minutes.

**Check:** at the end of the implementation, Vivado prints the timing of the
design. The setup slack (WNS) and the hold slack (WHS) must not be negative. If
one is, the build still succeeds, but the design may not work on the board.

## The outputs

| File | What it is |
| --- | --- |
| `build/hardware/bitstream/design_1_wrapper.bit` | The FPGA bitstream |
| `build/software/vitis/gpgpu_platform/export/gpgpu_platform/hw/sdt/ps7_init.tcl` | Starts the Zynq processor's clocks and DDR |
| `build/software/programs/ripple/ripple_boot_a9.elf` | The program |

Next: [Run on the board](board.md).

For what each stage does, and its settings, see
[Building the hardware](../guides/vivado.md) and [Building the host](../guides/vitis.md).
