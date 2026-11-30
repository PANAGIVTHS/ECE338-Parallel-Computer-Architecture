# RISC-V GPGPU

<!-- [![Documentation](https://github.com/RISCV-GPGPU/GPGPU/actions/workflows/docs.yml/badge.svg)](https://github.com/RISCV-GPGPU/GPGPU/actions/workflows/docs.yml) -->

A small general-purpose GPU for FPGAs, written in SystemVerilog. Kernels are written
in C and built for RISC-V. All the lanes of the GPU run the same kernel in lockstep.
The design runs on a Zynq-7000 board, with a host program on its ARM processor and a
display over HDMI.

**[Website](https://riscv-gpgpu.github.io/)** ·
**[Documentation](https://riscv-gpgpu.github.io/GPGPU/)**

<p align="center"><img src="docs/manual/images/cube.gif" alt="A flat-shaded cube spinning in perspective over a dark gradient" width="70%"></p>

*The `cube` kernel, 32 lanes, 1280×720, one frame per run of the kernel.*

## Getting started

On Linux, with Python 3.11 or newer, Verilator 5, GNU make, GCC and a bare-metal
RISC-V GCC:

```bash
git clone https://github.com/RISCV-GPGPU/GPGPU.git
cd GPGPU
./gpgpu doctor                        # check the tools on your machine
./gpgpu rtl all                       # simulate the GPU on its test suites
./gpgpu software programs:cube:all    # build a kernel
```

The first run installs the Python packages it needs in `.venv`. `./gpgpu --help`
lists the categories of tasks, and `./gpgpu <category> --help` the tasks of one.

To build the hardware with Vivado and run kernels on the board, follow
[Getting started](https://riscv-gpgpu.github.io/GPGPU/getting-started/) in the
documentation.

## In the repository

| Folder | What is in it |
| --- | --- |
| `hardware/rtl/gpgpu/` | The GPU, in SystemVerilog |
| `hardware/bd/` | The Vivado block design around it |
| `software/programs/` | Kernels, and the runtime they use |
| `software/host/` | The host program and its driver |
| `tests/hardware/rtl/` | The RTL test benches and test cases |
| `tools/gpgpu/` | The `./gpgpu` command, which builds, tests and runs all of it |
| `docs/manual/` | The documentation, also readable here on GitHub |

More for contributors:

- [The gpgpu command](tools/gpgpu/README.md): how it is built, and how to add a task
- [The programs](software/programs/README.md): how to write and build a kernel
- [The block design](hardware/bd/README.md): why it is the way it is
- [Writing documentation](docs/manual/contributing/documentation.md): how to see and build the documentation locally

## Team

The project started in the course ECE338 Parallel Computer Architecture, at the
Department of Electrical and Computer Engineering of the University of Thessaly.

- Jason Nikas ([@ACrispyCookie](https://github.com/ACrispyCookie))
- Dimitrios Tsiantos ([@TsiantosD](https://github.com/TsiantosD))
- Panagiotis Nikolaos Tsogkas ([@PANAGIVTHS](https://github.com/PANAGIVTHS))

## Third-party code

These folders come from others, and keep their own licenses:

| Folder | From | License |
| --- | --- | --- |
| `hardware/rtl/rgb2dvi/` | [Digilent vivado-library](https://github.com/Digilent/vivado-library): the RGB to DVI encoder of the HDMI output | MIT (`License.txt`); the sources' headers say BSD 3-clause |
| `hardware/rtl/tmds_v1_0/` | Digilent vivado-library: the TMDS interface definition | As `rgb2dvi` |
| `hardware/rtl/smart_zynq_sl/` | hellofpga.com: the Vivado board files of the Smart Zynq SL | None stated |
