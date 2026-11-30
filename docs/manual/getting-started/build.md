# Build the hardware and the host

This stage makes the three files the board needs: the bitstream of the FPGA, the
initialization script of the Zynq processor, and the host program that runs on
it. It needs Vivado and Vitis 2025.2, from [Install the tools](install.md#for-the-hardware).

## Choose the kernel that runs at boot

The host program can run one kernel from the moment it starts, over and over,
until you press a key on the serial port. That is the easiest way to see the
GPU work. Turn it on in `config/local.yaml`:

```yaml
software:
  host:
    autorun:
      enabled: true
      program: ripple
```

`ripple` draws moving rings and patterns over the whole display, and changes
every frame, so you can tell at a glance that the GPU is running. The program is
built into the host program; to run another one, change `program` and build the
host again.

## Build

```bash
./gpgpu vivado system:build    # the bitstream and the hardware platform (XSA)
./gpgpu vitis build:all        # the host program, on that platform
```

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
| `build/software/vitis/gpgpu_host/build/gpgpu_host.elf` | The host program |

Next: [Run on the board](board.md).

For what each stage does, and its settings, see
[Building the hardware](../guides/vivado.md) and [Building the host](../guides/vitis.md).
