# Install the tools

Simulation needs only open-source tools. Building the hardware also needs AMD's
Vivado and Vitis.

## For the simulation

| Tool | Version | Used for |
| --- | --- | --- |
| Python | 3.11 or newer | The `./gpgpu` command |
| Verilator | 5; the team uses 5.054 | Simulating the RTL |
| GNU make, GCC and G++ | Any recent | Building the simulations and the native programs |
| RISC-V GCC for bare metal (`*-elf-gcc`) | Any recent | Compiling the kernels for `rv32im` |
| [uv](https://docs.astral.sh/uv/) | Optional | Installing the Python packages faster |

The package names differ between distributions:

| Distribution | Command |
| --- | --- |
| Arch Linux | `sudo pacman -S python make gcc verilator riscv64-elf-gcc` |
| Debian, Ubuntu | `sudo apt install python3 python3-venv make g++ verilator gcc-riscv64-unknown-elf` |
| Fedora | `sudo dnf install python3 make gcc-c++ verilator`, and the RISC-V GCC below |

If your distribution has no bare-metal RISC-V GCC, take the prebuilt
[xPack RISC-V GCC](https://xpack-dev-tools.github.io/riscv-none-elf-gcc-xpack/):
unpack it and use its `bin/riscv-none-elf-gcc`.

A Verilator older than 5 cannot build the test benches. If your distribution's
is older, build Verilator from source as its
[guide](https://verilator.org/guide/latest/install.html) shows.

### Point `./gpgpu` at your tools

`./gpgpu` looks for `riscv64-unknown-elf-gcc`, `verilator`, `gcc`, `g++` and `make`
on your `PATH`. When a name differs on your system, write the actual one in
`config/local.yaml`. This file is only on your machine, and git ignores it. For
example, on Arch Linux:

```yaml
tools:
  riscv_gcc:
    command: riscv64-elf-gcc
```

With the xPack compiler, use the full path of `riscv-none-elf-gcc`. The command
must end in `-gcc`: `./gpgpu` finds `objdump` and `nm` beside it.

### Check

```bash
./gpgpu doctor
```

Every row of the table must say `OK`, except `vivado`, `vitis`, `ssh`, `scp` and
`surfer`, which simulation does not use.

## For the hardware

Vivado and Vitis **2025.2** exactly: `./gpgpu` stops with a message on any other
version.

1. Download the AMD Unified Installer 2025.2 for Linux from the
   [AMD downloads page](https://www.xilinx.com/support/download.html). It needs a
   free AMD account.
2. Install **Vitis**, which includes Vivado. The free edition is enough for the
   Zynq-7020; select at least the **Zynq-7000** devices.
3. Install the cable drivers, as root, so that the JTAG cable is found:

    ```bash
    sudo <install-dir>/2025.2/data/xicom/cable_drivers/lin64/install_script/install_drivers/install_drivers
    ```

4. Put the tools on your `PATH` in each shell that runs `./gpgpu`:

    ```bash
    source <install-dir>/2025.2/Vitis/settings64.sh
    ```

    Or write their paths in `config/local.yaml` instead:

    ```yaml
    tools:
      vivado:
        command: <install-dir>/2025.2/Vivado/bin/vivado
      vitis:
        command: <install-dir>/2025.2/Vitis/bin/vitis
    ```

`./gpgpu doctor` must now also say `OK` for `vivado` and `vitis`.

> **Note:** AMD supports only some distributions, such as Ubuntu and Red Hat. On
> others the tools usually work, but may ask for extra libraries when they start.
> Install the libraries they name with your package manager.

Next: [Simulate the GPU](simulate.md).
