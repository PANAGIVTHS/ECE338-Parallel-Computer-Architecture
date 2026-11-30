# Run on the board

You load the bitstream and the host program over JTAG, then talk to the host
program over the board's serial port.

## Connect the board

1. Set the board to boot over **JTAG**; its boot mode switches are described in
   the board's manual.
2. Connect the HDMI output to a display.
3. Connect the board's JTAG and its USB serial port to the PC, and power the
   board.

The serial port appears as `/dev/ttyUSB0`, or the next free number. To use it
without `sudo`, add yourself to the group that owns it, then log in again:

```bash
ls -l /dev/ttyUSB0                  # the group is usually dialout or uucp
sudo usermod -aG <group> "$USER"
```

## Open the serial port

In a second terminal, open the serial port at 115200 baud, 8 data bits, no
parity and 1 stop bit, with any terminal program. For example:

```bash
picocom -b 115200 /dev/ttyUSB0      # quit with Ctrl-A Ctrl-X
```

Open it before you load the host program, or you miss its first lines.

## Load the board

Save this script as `program.tcl` in the repository folder. It resets the board,
loads the bitstream, starts the processor and its DDR, and runs the host program:

```tcl
connect
targets -set -nocase -filter {name =~ "*APU*"}
rst -system
after 1000
fpga -file build/hardware/bitstream/design_1_wrapper.bit
targets -set -nocase -filter {name =~ "*APU*"}
source build/software/vitis/gpgpu_platform/export/gpgpu_platform/hw/sdt/ps7_init.tcl
ps7_init
ps7_post_config
targets -set -nocase -filter {name =~ "*A9*#0"}
dow build/software/vitis/gpgpu_host/build/gpgpu_host.elf
con
disconnect
```

Run it with the debugger of Vitis:

```bash
xsdb program.tcl
```

`xsdb` is in `<install-dir>/2025.2/Vitis/bin/`. Run it again every time you
power the board up or rebuild.

> **Note:** A `./gpgpu` command that does this is planned.

## Check the result

With the kernel at boot turned on, as in [Build](build.md#choose-the-kernel-that-runs-at-boot),
the serial port shows a line such as:

```text
AUTORUN: ripple, args 0x... 0x... 0x... 0x00000000; press a key to stop
```

and the display shows red rings moving out of the centre, over green and blue
patterns that scroll across it.

> **Note:** Photos of the display and a short video of the whole flow will be
> added here.

Press any key in the serial terminal to stop the kernel. The host program then
prints how many times the kernel ran, and waits for commands: type `help` for
the list. For example, `bench 100` runs the kernel 100 times and reports the
frame rate.

## Without building

Each [release](https://github.com/RISCV-GPGPU/GPGPU/releases) of the project
has the three files of [Build](build.md#the-outputs), built with `ripple` at boot.
Download them, put them at the paths of the script above, or change its paths,
and load the board as above. This needs only `xsdb`, which comes with Vitis.

## Another board

The design is made for the Smart Zynq SL. Another board with a Zynq-7020 needs:

- its own constraints file, in place of `hardware/constraints/smart_zynq.xdc`,
  for the HDMI pins, the clock and the reset;
- its part number in `hardware.fpga.part`, in `config/local.yaml`, if it differs
  from `xc7z020clg484-1`;
- the settings of its processor, such as the DDR type and the serial port
  pins, in the block design: see `hardware/bd/README.md`.
